#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Strict guest syscall transcript and coverage gate; no emulator result is an oracle."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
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


def transcript(path):
    data = path.read_bytes()
    if not data or len(data) % 16:
        raise Mismatch(f"invalid transcript length from {path}: {len(data)} bytes")
    result = {}
    for nr, case, val in struct.iter_unpack("<IIq", data):
        key = (nr, case)
        if key in result:
            raise Mismatch(f"{path}: duplicate record {key}")
        result[key] = val
    return result


def compare_values(label, records, values):
    missing = records.keys() - values.keys()
    unexpected = values.keys() - records.keys()
    if missing or unexpected:
        raise Mismatch(f"{label}: missing {sorted(missing)}, unexpected {sorted(unexpected)}")
    errors = []
    for key, row in records.items():
        expected, actual = row["expected"], values[key]
        if expected != actual:
            errors.append(f"{label} __NR_{row['syscall']}/{row['case']} {row['description']}: "
                          f"expected {expected}, actual {actual}")
    if errors:
        raise Mismatch("\nMISMATCH ".join(errors))


def compare(args):
    records, ex, _ = expect_spec(args.spec, args.inventory)
    if args.mutate:
        # Simulate one wrong result expectation without putting a broken source in the branch.
        first = next(iter(records.values()))
        first["expected"] += 1
    want_exit = ex["expected"]
    if args.native_exit != want_exit or args.actual_exit != want_exit:
        raise Mismatch(f"__NR_{ex['syscall']} exit status: expected {want_exit}, "
                       f"native {args.native_exit}, {args.mode} {args.actual_exit}")
    native, actual = transcript(args.native), transcript(args.actual)
    compare_values("native", records, native)
    compare_values(args.mode, records, actual)
    # Both are compared independently to the documented expectations. In addition
    # retain the observed native reference and actual value for every record.
    if native != actual:
        raise Mismatch("Native and translated transcripts differ")
    report = {
        "mode": args.mode, "spec_sha256": digest(args.spec),
        "inventory_sha256": digest(args.inventory),
        "native_sha256": digest(args.native), "actual_sha256": digest(args.actual),
        "exit": dict(ex, native=args.native_exit, actual=args.actual_exit),
        "records": [
            dict(row, native=native[key], actual=actual[key])
            for key, row in sorted(records.items())
        ],
    }
    if args.result:
        write_json(args.result, report)
    print(f"{args.mode}: {len(records)} observed values + exact process exit {want_exit} match native ARM")


def read_names(path):
    lines = [line.strip() for line in path.read_text(encoding="utf-8").splitlines()]
    names = [line for line in lines if line and not line.startswith("#")]
    if len(names) != len(set(names)):
        raise ValueError(f"Duplicate items in {path}")
    return set(names)


def summarize(args):
    records, ex, syscalls = expect_spec(args.spec, args.inventory)
    reports = {}
    for path in sorted(args.reports.glob("programs-report-*/result.json")):
        report = read_json(path)
        mode = report["mode"]
        if mode not in MODES or mode in reports:
            raise ValueError(f"Unexpected or duplicate report for {mode}")
        if (report["spec_sha256"] != digest(args.spec) or
                report["inventory_sha256"] != digest(args.inventory)):
            raise ValueError(f"Report {mode} used a different expectation or syscall table")
        seen = {}
        for row in report["records"]:
            key = (row["nr"], row["case"])
            reference = records.get(key)
            if (not reference or key in seen or
                    row != dict(reference, native=reference["expected"], actual=reference["expected"])):
                raise Mismatch(f"{mode}: invalid value evidence {row}")
            seen[key] = row
        if seen.keys() != records.keys() or report["exit"] != dict(
                ex, native=ex["expected"], actual=ex["expected"]):
            raise Mismatch(f"{mode}: incomplete records or exit evidence")
        reports[mode] = report
    if set(reports) != set(MODES):
        raise Mismatch(f"missing mode reports: {sorted(set(MODES) - reports.keys())}")
    if len({r["native_sha256"] for r in reports.values()}) != 1:
        raise Mismatch("The translated modes did not use the same ARM reference transcript")

    covered = {f"syscall/{row['syscall']}" for row in records.values()}
    covered.add(f"syscall/{ex['syscall']}")
    supported = {f"syscall/{name}" for name, row in syscalls.items() if row["supported"]}
    features = read_names(args.features)
    if any(name.startswith("syscall/") for name in features):
        raise ValueError("Program feature inventory must not duplicate syscall names")
    remaining = (supported | features) - covered
    pending = read_names(args.pending)
    if remaining != pending:
        raise Mismatch(f"unlisted missing coverage: {sorted(remaining - pending)}; "
                       f"already tested or unknown still listed: {sorted(pending - remaining)}")
    if args.previous and not pending <= read_names(args.previous):
        raise Mismatch(f"new pending items: {sorted(pending - read_names(args.previous))}")

    names = {f"syscall/{name}" for name in syscalls} | features
    lines = ["# ARM64 program coverage", "",
             f"Value-verified syscalls: **{len(covered)} / {len(supported)}**. "
             f"Pending supported items: **{len(remaining)}** "
             f"({len(supported - covered)} syscalls, {len(features)} other program features).",
             f"Each mode: {len(records)} value records and one exact exit status.",
             "", "Explicit ENOSYS cases are not supported in the generated syscall table. "
             "Dynamic host-specific values (e.g. inode, fd) are checked through recorded "
             "invariants rather than comparing arbitrary numeric identities across machines.",
             "", "| Item | Native ARM | " + " | ".join(MODES) + " |", "|---|---|---|---|---|"]
    for item in sorted(names):
        if item in covered:
            status = "value checked"
        elif item in remaining:
            status = "pending"
        else:
            status = "unsupported (explicit ENOSYS)"
        lines.append("| " + item + " | " + " | ".join([status] * 4) + " |")
    output = "\n".join(lines) + "\n"
    args.output.write_text(output, encoding="utf-8")
    print(output, end="")
    print("Pending gate: exact match; no missing or stale listed coverage")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    p = commands.add_parser("inventory")
    p.add_argument("header", type=Path)
    p.add_argument("output", type=Path)
    p = commands.add_parser("compare")
    for name in ("spec", "inventory", "native", "actual"):
        p.add_argument(name, type=Path)
    p.add_argument("native_exit", type=int)
    p.add_argument("actual_exit", type=int)
    p.add_argument("--mode", choices=("native", *MODES), required=True)
    p.add_argument("--result", type=Path)
    p.add_argument("--mutate", action="store_true")
    p = commands.add_parser("summarize")
    for name in ("spec", "inventory", "features", "pending", "reports", "output"):
        p.add_argument(name, type=Path)
    p.add_argument("--previous", type=Path)
    args = parser.parse_args()
    try:
        if args.command == "inventory":
            inventory(args.header, args.output)
        elif args.command == "compare":
            compare(args)
        else:
            summarize(args)
    except Mismatch as error:
        print(f"MISMATCH {error}", file=sys.stderr)
        return 1
    except (OSError, ValueError, KeyError, TypeError) as error:
        print(f"programs: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
