#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check ordinary argv[0] display names using only the single owned test ELF."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess as sp
import tempfile

CASES = {
    "basename": "arm-target",
    "label": "ordinary-worker",
    "text-name": "./display-name.txt",
}
IMAGE = "b7-image/arm-target"
TEXT_NAME = "display-name.txt"
TEXT = b"Ordinary display-name fixture, not an executable.\n"
ROW = struct.Struct("<IIqII")


KNOWN_PATH = Path(__file__).with_name("argv0-known-failures.json")
KNOWN_MODES = ("interpret-only", "lite-translate-or-interpret", "two-gear", "android")


def known_registry():
    doc = json.loads(KNOWN_PATH.read_text(encoding="utf-8"))
    if set(doc) != {"run", "head", "cases"} or type(doc["run"]) is not int or not re.fullmatch(r"[a-f0-9]{40}", doc["head"]):
        raise ValueError("Invalid display-name known-error provenance")
    entries = doc["cases"]
    if set(entries) != set(KNOWN_MODES):
        raise ValueError("Missing or unexpected display-name known-error mode")
    for mode, cases in entries.items():
        if set(cases) != set(CASES):
            raise ValueError(f"Incomplete display-name known-error registry: {mode}")
        for value in cases.values():
            if (set(value) != {"exit", "stderr", "records"} or
                    type(value["exit"]) is not int or
                    not isinstance(value["stderr"], str) or
                    value["records"] != "one-pre-exec-getpid"):
                raise ValueError("Invalid exact display-name known-error entry")
    return entries


def observed_failure(raw, stderr, rc, directory):
    kind = None
    if len(raw) == ROW.size:
        nr, label, value, thread, rnd = ROW.unpack(raw)
        if (nr, label, thread, rnd) == (172, 410, 0, 0) and value > 0:
            kind = "one-pre-exec-getpid"
    try:
        # The only variable text is the exact case directory, not arbitrary
        # prefixes, paths, lines, whitespace, or other diagnostics.
        message = stderr.decode("utf-8")
        message = None if "<CASE_DIR>" in message else message.replace(directory, "<CASE_DIR>")
    except UnicodeError:
        message = None
    return {"exit": rc, "stderr": message, "records": kind}


def adjudicate(mode, case, row, raw, stderr):
    actual = observed_failure(raw, stderr, row["actual"]["exit"], row["directory"])
    want = known_registry()[mode][case]
    row["known_observed"] = actual
    row["known_wrong"] = not row["passed"] and actual == want
    if not row["known_wrong"]:
        row["errors"].append("known display-name failure changed or unexpectedly passed")
    return row


def failed_normalized(rc):
    return {"argc": None, "argv0": None, "exact_name": None,
            "pid_preserved": False, "image_is_owned_target": False, "exit": rc}


def android_known_measurement(entry, row):
    case = entry.removeprefix("program:exec-argv0-")
    if case not in CASES or entry != "program:exec-argv0-" + case:
        return False
    want = known_registry()["android"][case]
    def same(left, right):
        return json.dumps(left, sort_keys=True) == json.dumps(right, sort_keys=True)

    return (row.get("status") == "known wrong"
            and same(row.get("known_observed"), want)
            and same(row.get("expected"), expected(CASES[case]))
            and same(row.get("actual"), failed_normalized(want["exit"])))



def save(path, data):
    temporary = path.with_suffix(".partial")
    temporary.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    temporary.replace(path)


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def expected(name):
    return {"argc": 2, "argv0": name, "exact_name": 1,
            "pid_preserved": True, "image_is_owned_target": True, "exit": 53}


def checked(raw, stderr, exit_code, directory, name):
    """Retain every raw record and the own /proc/self/exe link.

    Normalize only the different absolute temporary directories and PIDs.
    No successful-exit inference, expected-only rows, or alternative program
    execution. The raw artifact makes missing/failed cases distinguishable.
    """
    values = {}
    errors = []
    if len(raw) % ROW.size:
        errors.append("truncated binary result")
    for nr, label, value, thread, rnd in ROW.iter_unpack(raw[:len(raw)//ROW.size*ROW.size]):
        key = (nr, label, thread, rnd)
        if key in values:
            errors.append(f"duplicate record {key}")
        values[key] = value

    def get(nr, label):
        return values.get((nr, label, 0, 0))

    want_keys = {(172, 410, 0, 0), (172, 411, 0, 0), (78, 410, 0, 0)}
    want_keys |= {(221, label, 0, 0) for label in range(411, 417)}
    if set(values) != want_keys:
        errors.append("unexpected or missing replacement observations")
    length = get(221, 412)
    words = [get(221, 414+i) for i in range(3)]
    data = None
    if type(length) is int and 0 <= length <= 24 and all(
            type(word) is int and 0 <= word < 2**64 for word in words):
        packed = b"".join(word.to_bytes(8, "little") for word in words)
        if packed[length:] != bytes(24-length):
            errors.append("nonzero bytes beyond observed name length")
        data = packed[:length].decode("ascii", "backslashreplace")
    links = re.findall(rb"(?m)^B7_SELF_IMAGE=([^\r\n]+)\r?$", stderr)
    link = links[0].decode("utf-8", "backslashreplace") if len(links) == 1 else None
    if len(links) != 1 or get(78, 410) != len(links[0]):
        errors.append("missing/inconsistent self-image readlink bytes")
    first = get(172, 410)
    second = get(172, 411)
    normalized = {
        "argc": get(221, 411), "argv0": data, "exact_name": get(221, 413),
        "pid_preserved": type(first) is int and first > 0 and first == second,
        "image_is_owned_target": link == directory + "/" + IMAGE,
        "exit": exit_code,
    }
    if normalized != expected(name):
        errors.append("ordinary replacement value differs from native ABI oracle")
    return {"actual": normalized, "expected": expected(name), "raw_self_image": link,
            "expected_self_image": directory + "/" + IMAGE,
            "raw_records": [[*key, value] for key, value in sorted(values.items())],
            "errors": errors, "passed": not errors}


def read_reference(directory, probe):
    return read_reference_receipts(directory, digest(probe))


def read_reference_receipts(directory, probe_sha256):
    report = json.loads((directory / "results.json").read_text(encoding="utf-8"))
    if (not re.fullmatch(r"[0-9a-f]{64}", probe_sha256) or
            report.get("mode") != "native" or report.get("probe_sha256") != probe_sha256):
        raise ValueError("Reference is not the independent same-ELF native run")
    if set(report.get("cases", {})) != set(CASES):
        raise ValueError("Incomplete independent native reference")
    for case, name in CASES.items():
        row = report["cases"][case]
        raw = (directory / f"{case}.bin").read_bytes()
        stderr = (directory / f"{case}.err").read_bytes()
        # Verify the original raw native receipt, not a stored PASS flag.
        replay = checked(raw, stderr, row["actual"]["exit"],
                         row["directory"], name)
        if not replay["passed"] or replay != {k: v for k, v in row.items() if k != "directory"}:
            raise ValueError(f"Native reference failed {case}")
    return report


def retain(out, case, raw, stderr, rc, directory, name):
    (out / f"{case}.bin").write_bytes(raw)
    (out / f"{case}.err").write_bytes(stderr)
    row = checked(raw, stderr, rc, directory, name)
    row["directory"] = directory
    return row


def local(probe, work, out, mode, runner, root, reference):
    if os.environ.get("GITHUB_ACTIONS") != "true":
        raise ValueError("This runner is reserved for hosted CI")
    probe = probe.resolve()
    work = work.resolve()
    baseline = read_reference(reference, probe) if mode != "native" else None
    report = {"mode": mode, "probe_sha256": digest(probe), "cases": {}}
    out.mkdir(parents=True, exist_ok=False)
    for case, name in CASES.items():
        with tempfile.TemporaryDirectory(prefix="syscall-", dir=work) as temporary:
            directory = Path(temporary).resolve()
            target = directory / IMAGE
            target.parent.mkdir()
            shutil.copyfile(probe, target)
            target.chmod(0o700)
            inert = directory / TEXT_NAME
            inert.write_bytes(TEXT)
            inert.chmod(0o600)
            prefix = [] if mode == "native" else [
                "bash", str(runner.resolve()), mode, str(root.resolve())]
            cmd = prefix + [str(target), "exec-argv0-" + case]
            try:
                result = sp.run(cmd, cwd=directory, stdout=sp.PIPE, stderr=sp.PIPE,
                                timeout=30, check=False)
                row = retain(out, case, result.stdout, result.stderr, result.returncode,
                             str(directory), name)
                if baseline and row["actual"] != baseline["cases"][case]["actual"]:
                    row["errors"].append("different from independent ARM native receipt")
                    row["passed"] = False
            except (OSError, sp.SubprocessError) as error:
                raw = getattr(error, "stdout", None) or b""
                err = getattr(error, "stderr", None) or b""
                row = retain(out, case, raw, err, None, str(directory), name)
                row["errors"].append(type(error).__name__)
                row["passed"] = False
            if mode != "native":
                adjudicate(mode, case, row, (out / f"{case}.bin").read_bytes(),
                           (out / f"{case}.err").read_bytes())
            report["cases"][case] = row
            save(out / "results.json", report)
            print(f"{mode}/{case}: {row['actual']}, "
                  f"known wrong={row.get('known_wrong', False)}, errors={row['errors']}", flush=True)
    return all(row["passed"] if mode == "native" else row["known_wrong"]
               for row in report["cases"].values())


def android(probe, reference, out, serial, adb, check_platform, remote):
    """Use the existing checked system registration, ordinary shell only."""
    baseline = read_reference(reference, probe)
    if os.environ.get("GITHUB_ACTIONS") != "true" or not re.fullmatch(r"emulator-\d+", serial):
        raise ValueError("Only this hosted disposable emulator may run the fixture")
    report = {"mode": "android", "probe_sha256": digest(probe), "cases": {}}
    out.mkdir(parents=True, exist_ok=False)
    shutil.copytree(reference, out.parent / "argv0-reference")
    adb("shell", "mkdir", remote)
    with tempfile.TemporaryDirectory() as temp:
        inert = Path(temp) / TEXT_NAME
        inert.write_bytes(TEXT)
        for case, name in CASES.items():
            directory = remote + "/" + case
            try:
                adb("shell", "mkdir", directory, directory + "/b7-image")
                path = directory + "/" + IMAGE
                adb("push", probe, path)
                adb("push", inert, directory + "/" + TEXT_NAME)
                adb("shell", "chmod", "700", path)
                adb("shell", "chmod", "600", directory + "/" + TEXT_NAME)
                if adb("shell", "sha256sum", path).split()[0] != report["probe_sha256"]:
                    raise ValueError("Android owned fixture differs from native ARM ELF")
                check_platform()
                # Fixed names in a freshly created shell-owned directory; the
                # kernel's actual product registration, not a manual runner.
                command = f"cd {directory} && ./{IMAGE} exec-argv0-{case}"
                result = sp.run(["adb", "-s", serial, "shell", "-T", command],
                                stdout=sp.PIPE, stderr=sp.PIPE, timeout=30, check=False)
                row = retain(out, case, result.stdout, result.stderr, result.returncode, directory, name)
                check_platform()
                if row["actual"] != baseline["cases"][case]["actual"]:
                    row["errors"].append("different from independent ARM native receipt")
                    row["passed"] = False
                adjudicate("android", case, row, result.stdout, result.stderr)
            except (OSError, ValueError, sp.SubprocessError) as error:
                raw = getattr(error, "stdout", None) or b""
                err = getattr(error, "stderr", None) or b""
                if isinstance(raw, str): raw = raw.encode()
                if isinstance(err, str): err = err.encode()
                # Preserve prior actual receipt if the post-case platform
                # check failed, rather than replace it with an empty file.
                if (out / f"{case}.bin").exists():
                    raw = (out / f"{case}.bin").read_bytes()
                    err = (out / f"{case}.err").read_bytes()
                    rc = result.returncode
                else:
                    rc = None
                row = retain(out, case, raw, err, rc, directory, name)
                row["errors"].append(str(error))
                row["passed"] = False
                row["known_wrong"] = False
                row["known_observed"] = observed_failure(raw, err, rc, directory)
            report["cases"][case] = row
            save(out / "results.json", report)
            print(f"android/{case}: {row['actual']}, errors={row['errors']}", flush=True)
    return report


def verify_android_case(base, program_report, stored, case):
    """Rebuild the Android ordinary comparison from raw independent receipts."""
    if program_report.get("mode") != "android" or set(program_report.get("cases", {})) != set(CASES):
        raise ValueError("Incomplete Android display-name receipt")
    native = read_reference_receipts(base / "argv0-reference", program_report["probe_sha256"])
    old = program_report["cases"][case]
    directory = "/data/local/tmp/digitalis-argv0-ci/" + case
    if old["directory"] != directory:
        raise ValueError("Wrong owned Android case directory")
    raw = (base / "argv0" / f"{case}.bin").read_bytes()
    stderr = (base / "argv0" / f"{case}.err").read_bytes()
    fresh = checked(raw, stderr, old["actual"]["exit"], directory, CASES[case])
    fresh["directory"] = directory
    if fresh["actual"] != native["cases"][case]["actual"]:
        fresh["errors"].append("different from independent ARM native receipt")
        fresh["passed"] = False
    adjudicate("android", case, fresh, raw, stderr)
    if fresh != old or not fresh["known_wrong"]:
        raise ValueError("Android raw display-name failure differs from the exact observed registry")
    if (stored.get("expected") != native["cases"][case]["actual"] or
            stored.get("actual") != fresh["actual"] or
            stored.get("known_observed") != fresh["known_observed"] or
            not android_known_measurement("program:exec-argv0-" + case, stored)):
        raise ValueError("Android display-name summary differs from raw evidence")



LINUX_COVERAGE = {
    "basename": "syscall/execve/argv0-basename",
    "label": "syscall/execve/argv0-display-name",
    "text-name": "syscall/execve/argv0-existing-nonexec-name",
}


def linux_raw_case(base, mode, native, report, case):
    """Recheck a previously retained ordinary name receipt; run no guest."""
    if mode not in KNOWN_MODES[:-1] or report.get("mode") != mode:
        raise ValueError("Wrong Linux ordinary-display receipt identity")
    if set(report.get("cases", {})) != set(CASES):
        raise ValueError("Missing or unexpected Linux display-name case")
    old = report["cases"][case]
    directory = old["directory"]
    if not isinstance(directory, str) or not directory.startswith("/"):
        raise ValueError("Missing ordinary fixture's actual case directory")
    raw = (base / "argv0-actual" / f"{case}.bin").read_bytes()
    stderr = (base / "argv0-actual" / f"{case}.err").read_bytes()
    fresh = checked(raw, stderr, old["actual"]["exit"], directory, CASES[case])
    fresh["directory"] = directory
    if fresh["actual"] != native["cases"][case]["actual"]:
        fresh["errors"].append("different from independent ARM native receipt")
        fresh["passed"] = False
    adjudicate(mode, case, fresh, raw, stderr)
    if fresh != old or not fresh["known_wrong"]:
        raise ValueError("Linux ordinary raw receipt differs from exact observed registry")


def linux_coverage_receipts(reports, available_modes):
    """Three specific display names; no new execution or unobserved identity claims."""
    modes = KNOWN_MODES[:-1]
    result = {item: ["not run"] * 4 for item in LINUX_COVERAGE.values()}
    errors = []
    reference = None
    references_agree = True
    for index, mode in enumerate(modes, 1):
        if mode not in available_modes:
            continue  # the normal shard-presence gate reports this
        base = reports / f"programs-report-{mode}-syscalls"
        try:
            actual = json.loads((base / "argv0-actual/results.json").read_text(encoding="utf-8"))
            native = read_reference_receipts(base / "reference/argv0", actual["probe_sha256"])
            if reference is None:
                reference = native
            elif native != reference:
                references_agree = False
                raise ValueError("Native display-name receipts disagree across modes")
        except (OSError, KeyError, TypeError, ValueError) as error:
            errors.append(f"{mode}: missing/invalid independent ordinary display receipts: {error}")
            continue
        for case, item in LINUX_COVERAGE.items():
            try:
                linux_raw_case(base, mode, native, actual, case)
            except (OSError, KeyError, TypeError, ValueError) as error:
                result[item][index] = "failed"
                errors.append(f"{mode}/{case}: invalid ordinary display-name result: {error}")
            else:
                result[item][index] = "known wrong"
    if reference is not None and references_agree:
        for statuses in result.values():
            statuses[0] = "value checked"
    elif not references_agree:
        for statuses in result.values():
            statuses[0] = "failed"
    return result, errors

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--mode", choices=("native", "interpret-only",
                                          "lite-translate-or-interpret", "two-gear"), required=True)
    parser.add_argument("--runner", type=Path)
    parser.add_argument("--root", type=Path)
    parser.add_argument("--reference", type=Path)
    args = parser.parse_args()
    if args.mode != "native" and not all((args.runner, args.root, args.reference)):
        parser.error("Translated case needs verified independent reference and runner")
    raise SystemExit(0 if local(args.probe, args.work, args.out, args.mode,
                               args.runner, args.root, args.reference) else 1)


if __name__ == "__main__":
    main()

