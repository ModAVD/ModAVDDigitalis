#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Strict guest syscall transcript and coverage gate; no emulator result is an oracle."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shlex
import struct
import subprocess
import sys

MODES = ("interpret-only", "lite-translate-or-interpret", "two-gear")


class Mismatch(Exception):
    """The program ran, but a value or exit status does not match."""


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def read_json(path):
    return json.loads(path.read_text(encoding="utf-8"))


def write_json(path, obj):
    path.write_text(json.dumps(obj, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def inventory(header, output):
    text = header.read_text(encoding="utf-8")
    cases = list(re.finditer(r"(?m)^\s*case\s+(\d+):[ \t]*//[ \t]*__NR_(\w+)[ \t]*$", text))
    if not cases:
        raise ValueError(f"No syscall cases in {header}")
    rows = []
    for pos, case in enumerate(cases):
        nr, name = int(case[1]), case[2]
        stop = cases[pos + 1].start() if pos + 1 < len(cases) else text.index("default:", case.end())
        block = text[case.end():stop]
        unsupported = f'TRACE("unsupported syscall __NR_{name}");' in block
        if unsupported:
            if "errno = ENOSYS;" not in block or "return -1;" not in block:
                raise ValueError(f"Unrecognized unsupported branch: {name}")
        elif not re.search(r"\breturn (?:syscall|RunGuestSyscall___NR_\w+)\(", block):
            raise ValueError(f"Unrecognized forwarding branch: {name}")
        rows.append({"nr": nr, "name": name, "supported": not unsupported})
    if len({r["nr"] for r in rows}) != len(rows) or len({r["name"] for r in rows}) != len(rows):
        raise ValueError("Duplicate syscall name or number")
    write_json(output, sorted(rows, key=lambda row: row["nr"]))
    print(f"Generated syscall inventory: {len(rows)} entries; "
          f"{sum(row['supported'] for row in rows)} forwarded or custom, "
          f"{sum(not row['supported'] for row in rows)} explicit ENOSYS branches")


def expect_spec(spec_path, inventory_path):
    spec = read_json(spec_path)
    syscalls = {r["name"]: r for r in read_json(inventory_path)}
    records = {}
    for row in spec["records"]:
        key = (row["nr"], row["case"])
        name = row["syscall"]
        entry = syscalls.get(name)
        if key in records or not entry or not entry["supported"] or entry["nr"] != key[0]:
            raise ValueError(f"Invalid or duplicate expected record: {row}")
        value = row["expected"]
        value = int(value, 0) if isinstance(value, str) else value
        if type(value) is not int:
            raise ValueError(f"Not an integer expectation: {row}")
        records[key] = dict(row, expected=value)
    ex = spec["exit"]
    if syscalls.get(ex["syscall"]) != {
        "name": ex["syscall"], "nr": ex["nr"], "supported": True
    } or not 1 <= ex["expected"] <= 125:
        raise ValueError(f"Invalid nonzero exit expectation: {ex}")
    if not records:
        raise ValueError("No value checks")
    return records, ex, syscalls


def groups_for(records, ex):
    groups = {row["syscall"]: row["nr"] for row in records.values()}
    groups[ex["syscall"]] = ex["nr"]
    return dict(sorted(groups.items()))


def run_groups(args):
    records, ex, _ = expect_spec(args.spec, args.inventory)
    groups = groups_for(records, ex)
    args.output.mkdir(parents=True, exist_ok=False)
    if args.mode == "native":
        prefix = []
    else:
        if not args.runner or not args.root:
            raise ValueError("Translated execution needs --runner and --root")
        prefix = ["bash", str(args.runner.resolve()), args.mode, str(args.root.resolve())]
    if args.simulate_failure_group and args.simulate_failure_group not in groups:
        raise ValueError(f"unknown negative-control group {args.simulate_failure_group}")
    index = {}
    for name, nr in groups.items():
        argument = "not-a-number" if name == args.simulate_failure_group else str(nr)
        cmd = prefix + [str(args.probe.resolve()), argument]
        row = {"nr": nr, "returncode": None, "execution_error": None}
        with (args.output / f"{nr}.bin").open("wb") as out, (args.output / f"{nr}.err").open("wb") as err:
            try:
                completed = subprocess.run(cmd, stdout=out, stderr=err, cwd=args.cwd,
                                           timeout=args.timeout, check=False)
                row["returncode"] = completed.returncode
            except subprocess.TimeoutExpired:
                row["execution_error"] = f"timeout after {args.timeout}s"
            except OSError as exc:
                row["execution_error"] = str(exc)
        index[name] = row
        reproduce = f"cd {shlex.quote(str(args.cwd.resolve()))} && {shlex.join(cmd)}"
        print(f"{args.mode} __NR_{name}: {row}; reproduce: {reproduce}", flush=True)
    # Even failures retain stdout/stderr and the execution index. The subsequent
    # compare step adjudicates all families, not the process launcher.
    write_json(args.output / "index.json", index)


def transcript(path):
    data = path.read_bytes()
    values, errors = {}, []
    if len(data) % 16:
        errors.append(f"trailing {len(data) % 16} bytes in transcript")
    # Keep every well-formed preceding observation if a later record was cut off.
    for nr, case, val in struct.iter_unpack("<IIq", data[:len(data) // 16 * 16]):
        key = (nr, case)
        if key in values:
            errors.append(f"duplicate transcript record {key}")
        else:
            values[key] = val
    return values, errors


def collect(directory, groups, records, ex, label):
    index_errors = []
    try:
        index = read_json(directory / "index.json")
        if type(index) is not dict:
            raise ValueError("index is not a dictionary")
        if set(index) != set(groups):
            index_errors.append(f"{label}: missing/unexpected group index entries: "
                                f"{sorted(set(index) ^ set(groups))}")
    except (OSError, ValueError, TypeError) as error:
        index = {}
        index_errors.append(f"{label}: cannot read execution index: {error}")
    report = {}
    for name, nr in groups.items():
        expected = {key: row for key, row in records.items() if row["syscall"] == name}
        result = index.get(name)
        errors = []
        rc = None
        if not isinstance(result, dict) or result.get("nr") != nr:
            errors.append("missing or invalid execution record")
        else:
            rc = result.get("returncode")
            if result.get("execution_error"):
                errors.append(str(result["execution_error"]))
            if rc != ex["expected"]:
                errors.append(f"exit: expected {ex['expected']}, actual {rc}")
        try:
            values, malformed = transcript(directory / f"{nr}.bin")
            errors.extend(malformed)
        except (OSError, ValueError) as error:
            values = {}
            errors.append(f"missing/invalid transcript: {error}")
        if expected.keys() != values.keys():
            errors.append(f"missing records {sorted(expected.keys() - values.keys())}; "
                          f"unexpected records {sorted(values.keys() - expected.keys())}")
        for key, row in expected.items():
            value = values.get(key)
            if value != row["expected"]:
                errors.append(f"{row['case']} {row['description']}: expected {row['expected']}, actual {value}")
        report[name] = {
            "exit": rc, "errors": errors,
            "values": [{"nr": key[0], "case": key[1], "value": values.get(key)}
                       for key in sorted(expected)],
        }
    return report, index_errors


def compare(args):
    records, ex, _ = expect_spec(args.spec, args.inventory)
    if args.mutate:
        first = next(iter(records.values()))
        first["expected"] += 1
    groups = groups_for(records, ex)
    native, nerrors = collect(args.native, groups, records, ex, "native")
    actual, aerrors = collect(args.actual, groups, records, ex, args.mode)
    errors = nerrors + aerrors
    result = {}
    for name, nr in groups.items():
        n, a = native[name], actual[name]
        for label, item in (("native", n), (args.mode, a)):
            for error in item["errors"]:
                # Preserve the individual numeric case label on a value disagreement.
                separator = "/" if error.split(" ", 1)[0].isdigit() else ": "
                errors.append(f"{label} __NR_{name}{separator}{error}")
        result[name] = {"nr": nr, "native": n, "actual": a}
    native_index = args.native / "index.json"
    report = {
        "mode": args.mode, "spec_sha256": digest(args.spec),
        "inventory_sha256": digest(args.inventory),
        "native_index_sha256": digest(native_index) if native_index.is_file() else None,
        "groups": result, "errors": errors,
    }
    if args.result:
        write_json(args.result, report)
    for error in errors:
        print(f"MISMATCH {error}", file=sys.stderr)
    checked = sum(not row["native"]["errors"] and not row["actual"]["errors"]
                  for row in result.values())
    print(f"{args.mode}: {checked}/{len(groups)} syscall families value checked; "
          f"{len(records)} scheduled observations plus explicit exit_group; "
          f"{len(errors)} mismatches; all families attempted")
    if errors:
        return 1
    print(f"{args.mode}: {len(records)} observed values + exact process exit {ex['expected']} match native ARM")
    return 0


def read_names(path):
    lines = [line.strip() for line in path.read_text(encoding="utf-8").splitlines()]
    names = [line for line in lines if line and not line.startswith("#")]
    if len(names) != len(set(names)):
        raise ValueError(f"Duplicate items in {path}")
    return set(names)


def assess_side(side, expected, ex):
    if not isinstance(side, dict):
        return "missing", False
    values = {}
    try:
        for row in side["values"]:
            key = row["nr"], row["case"]
            if key in values:
                return "duplicate evidence", False
            values[key] = row["value"]
        exact = values.keys() == expected.keys() and all(
            values[key] == row["expected"] for key, row in expected.items())
        correct = sum(values.get(key) == row["expected"] for key, row in expected.items())
        ok = exact and side["exit"] == ex["expected"] and not side["errors"]
    except (KeyError, TypeError):
        return "invalid evidence", False
    return ("value checked" if ok else f"failed ({correct}/{len(expected)} values)"), ok

def summarize(args):
    records, ex, syscalls = expect_spec(args.spec, args.inventory)
    groups = groups_for(records, ex)
    reports, failures = {}, []
    for path in sorted(args.reports.glob("programs-report-*/result.json")):
        try:
            report = read_json(path)
            mode = report["mode"]
            if mode not in MODES or mode in reports:
                raise ValueError(f"unexpected or duplicate report for {mode}")
            if (report["spec_sha256"] != digest(args.spec) or
                    report["inventory_sha256"] != digest(args.inventory)):
                raise ValueError(f"{mode}: wrong expectation or inventory hash")
            if set(report["groups"]) != set(groups):
                failures.append(f"{mode}: incomplete group report")
            reports[mode] = report
            failures.extend(report["errors"])
            mutation = path.parent / "mutation-status.txt"
            if not mutation.is_file() or mutation.read_text().strip() != "1":
                failures.append(f"{mode}: missing successful negative-control receipt")
        except (OSError, KeyError, ValueError, TypeError) as error:
            failures.append(f"invalid report {path.name}: {error}")
    for missing in sorted(set(MODES) - reports.keys()):
        failures.append(f"missing mode report: {missing}")
    if args.simulate_missing_group:
        name = args.simulate_missing_group
        if name not in groups or MODES[0] not in reports:
            raise ValueError(f"cannot simulate missing group {name}")
        reports[MODES[0]]["groups"].pop(name, None)
        failures.append(f"negative control: removed {name} from {MODES[0]} report")
    reference_hashes = {r["native_index_sha256"] for r in reports.values()}
    if len(reference_hashes) != 1 or None in reference_hashes:
        failures.append("translated modes did not record the same ARM reference index")

    covered, statuses = set(), {}
    for name, nr in groups.items():
        want = {key: row for key, row in records.items() if row["syscall"] == name}
        native_status = []
        translated = []
        for mode in MODES:
            group = reports.get(mode, {}).get("groups", {}).get(name)
            if not isinstance(group, dict) or group.get("nr") != nr:
                translated.append(("missing", False))
                continue
            native_status.append(assess_side(group.get("native"), want, ex))
            translated.append(assess_side(group.get("actual"), want, ex))
        native_ok = bool(native_status) and all(ok for _, ok in native_status)
        native = "value checked" if native_ok else next(
            (status for status, ok in native_status if not ok), "missing")
        if native_ok and all(ok for _, ok in translated):
            covered.add(f"syscall/{name}")
        statuses[f"syscall/{name}"] = [native, *(status for status, _ in translated)]
    supported = {f"syscall/{name}" for name, row in syscalls.items() if row["supported"]}
    features = read_names(args.features)
    if any(name.startswith("syscall/") for name in features):
        raise ValueError("Program feature inventory must not duplicate syscall names")
    remaining = (supported | features) - covered
    pending = read_names(args.pending)
    if remaining != pending:
        failures.append(f"unlisted missing coverage: {sorted(remaining - pending)}; "
                        f"already tested or unknown still listed: {sorted(pending - remaining)}")
    if args.previous:
        previous = read_names(args.previous)
        if not pending <= previous:
            failures.append(f"new pending items: {sorted(pending - previous)}")

    names = {f"syscall/{name}" for name in syscalls} | features
    lines = ["# ARM64 program coverage", "", "## Failures"]
    lines += [f"- {error}" for error in dict.fromkeys(failures)] or ["None."]
    lines += ["", f"Value-verified syscalls: **{len(covered)} / {len(supported)}**. "
              f"Pending or failed supported items: **{len(remaining)}** "
              f"({len(supported - covered)} syscalls, {len(features)} other program features).",
              f"Each mode: {len(records)} scheduled value records; {len(groups)} independent processes.",
              "", "Explicit ENOSYS cases are not supported in the generated syscall table. "
              "Dynamic host-specific values (e.g. inode, fd) are checked through recorded "
              "invariants rather than comparing arbitrary numeric identities across machines.",
              "", "| Item | Native ARM | " + " | ".join(MODES) + " |", "|---|---|---|---|---|"]
    for item in sorted(names):
        if item in statuses:
            status = statuses[item]
        elif item in remaining:
            status = ["pending"] * 4
        else:
            status = ["unsupported (explicit ENOSYS)"] * 4
        lines.append("| " + item + " | " + " | ".join(status) + " |")
    output = "\n".join(lines) + "\n"
    args.output.write_text(output, encoding="utf-8")
    print(output, end="")
    if failures:
        print("Coverage gate failed; partial table retained", file=sys.stderr)
        return 1
    print("Pending gate: exact match; no missing or stale listed coverage")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    p = commands.add_parser("inventory")
    p.add_argument("header", type=Path)
    p.add_argument("output", type=Path)
    p = commands.add_parser("run")
    for name in ("spec", "inventory", "probe", "cwd", "output"):
        p.add_argument(name, type=Path)
    p.add_argument("--mode", choices=("native", *MODES), required=True)
    p.add_argument("--runner", type=Path)
    p.add_argument("--root", type=Path)
    p.add_argument("--timeout", type=int, default=30)
    p.add_argument("--simulate-failure-group", help="negative control; pass one invalid guest argument")
    p = commands.add_parser("compare")
    for name in ("spec", "inventory", "native", "actual"):
        p.add_argument(name, type=Path)
    p.add_argument("--mode", choices=("native", *MODES), required=True)
    p.add_argument("--result", type=Path)
    p.add_argument("--mutate", action="store_true")
    p = commands.add_parser("summarize")
    for name in ("spec", "inventory", "features", "pending", "reports", "output"):
        p.add_argument(name, type=Path)
    p.add_argument("--previous", type=Path)
    p.add_argument("--simulate-missing-group", help="negative control; drop one group from one mode")
    args = parser.parse_args()
    try:
        if args.command == "inventory":
            inventory(args.header, args.output)
        elif args.command == "run":
            run_groups(args)
        elif args.command == "compare":
            return compare(args)
        else:
            return summarize(args)
    except (OSError, ValueError, KeyError, TypeError) as error:
        print(f"programs: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
