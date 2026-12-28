#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Package the host test ELF and diagnose the signal-lock suite on hosted Linux."""
import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tarfile
import time

SUITE = "GuestSignalLock"
TEST_BIN = "berberis_arm64_host_tests"
LIMIT = 30.0
TRACE_AT = 15.0
# Patch 0040 intentionally checks progress every 3 s for 10 rounds in this test.
# Enforce its existing progress assertions, not a harness timeout before round 7.
LONG_CHECK = "GuestSignalLock.TwoKindsOfThreads"
LONG_LIMIT = 45.0
LONG_TRACE_AT = 35.0


def pack(top, destination):
    host = top / "out/host/linux-x86"
    source = host / "nativetest64" / TEST_BIN / TEST_BIN
    root = destination / "signal-host"
    (root / "bin").mkdir(parents=True)
    (root / "lib64").mkdir()
    queue = [(source, root / "bin" / TEST_BIN)]
    seen = set()
    while queue:
        src, dst = queue.pop()
        if dst in seen:
            continue
        seen.add(dst)
        shutil.copy2(src, dst, follow_symlinks=True)
        elf = subprocess.check_output(["readelf", "-d", dst], text=True)
        for soname in re.findall(r"Shared library: \[([^\]]+)\]", elf):
            candidate = host / "lib64" / soname
            if candidate.is_file():
                queue.append((candidate, root / "lib64" / soname))
    with (root / "SHA256SUMS").open("w") as sums:
        for path in sorted(p for p in root.rglob("*") if p.is_file() and p.name != "SHA256SUMS"):
            print(hashlib.sha256(path.read_bytes()).hexdigest(), path.relative_to(root),
                  sep="  ", file=sums)
    with tarfile.open(destination / "signal-host-tests.tar.gz", "w:gz") as archive:
        archive.add(root, arcname=root.name)


def owned_pids(group):
    # The test is started in a fresh session; do not attach to any other group.
    found = []
    for path in Path("/proc").iterdir():
        if not path.name.isdigit():
            continue
        try:
            fields = (path / "stat").read_text().rsplit(")", 1)[1].split()
            if int(fields[2]) == group and int(fields[3]) == group:
                found.append(int(path.name))
        except (OSError, ValueError, IndexError):
            continue
    return sorted(found)


def capture(pid, group, output, budget):
    if pid not in owned_pids(group):
        return
    with output.open("wb") as stream:
        try:
            subprocess.run(["ps", "-L", "-p", str(pid), "-o", "pid,tid,stat,time,wchan"],
                           stdout=stream, stderr=subprocess.STDOUT, timeout=1, check=False)
        except (OSError, subprocess.TimeoutExpired) as error:
            stream.write(f"Thread state unavailable: {error}\n".encode())
        if pid not in owned_pids(group):
            return
        command = ["sudo", "-n", "timeout", "-k", "1", str(budget), "gdb", "-nx", "-batch",
                   "-iex", "set auto-load off", "-ex", "set debuginfod enabled off",
                   "-ex", "thread apply all bt", "-ex", "detach", "-p", str(pid)]
        try:
            result = subprocess.run(command, stdout=stream, stderr=subprocess.STDOUT,
                                    timeout=budget + 2, check=False)
            stream.write(f"\ngdb exit={result.returncode}\n".encode())
        except (OSError, subprocess.TimeoutExpired) as error:
            stream.write(f"\ngdb failed or timed out: {error}\n".encode())


def capture_group(group, prefix, budget):
    pids = owned_pids(group)
    if not pids:
        return []
    with concurrent.futures.ThreadPoolExecutor(max_workers=len(pids)) as executor:
        list(executor.map(lambda pid: capture(pid, group, prefix.with_name(
            prefix.name + f"-pid{pid}.stack.txt"), budget), pids))
    return pids


def case_names(binary, env):
    raw = subprocess.check_output([binary, "--gtest_color=no", "--gtest_list_tests",
                                   f"--gtest_filter={SUITE}.*"],
                                  cwd=binary.parent, env=env, text=True, timeout=30)
    active = False
    names = []
    for line in raw.splitlines():
        if line.startswith(SUITE + "."):
            active = True
        elif line.startswith("  ") and active and line.strip():
            name = line.strip().split()[0]
            if re.fullmatch(r"[A-Za-z0-9_]+", name):
                names.append(f"{SUITE}.{name}")
        elif line and not line.startswith(" "):
            active = False
    if not names or len(set(names)) != len(names):
        raise ValueError(f"Cannot enumerate {SUITE}.*")
    return names


def run_case(binary, env, name, prefix):
    output = prefix.with_name(prefix.name + ".txt")
    trace = []
    timed_out = False
    limit, trace_at = (LONG_LIMIT, LONG_TRACE_AT) if name == LONG_CHECK else (LIMIT, TRACE_AT)
    with output.open("wb") as log:
        proc = subprocess.Popen([binary, "--gtest_color=no", f"--gtest_filter={name}",
                                 f"--gtest_output=xml:{prefix.resolve()}.xml"],
                                cwd=binary.parent, env=env, stdout=log,
                                stderr=subprocess.STDOUT, start_new_session=True)
        started = time.monotonic()
        traced = False
        try:
            while proc.poll() is None:
                elapsed = time.monotonic() - started
                if elapsed >= limit:
                    timed_out = True
                    break
                if elapsed >= trace_at and not traced:
                    traced = True
                    trace = capture_group(proc.pid, prefix, max(1.0, limit - trace_at - 4))
                time.sleep(0.05)
        finally:
            # Kill only the new group belonging to this specific test invocation.
            if proc.poll() is None or owned_pids(proc.pid):
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
            rc = proc.wait()
    elapsed = round(time.monotonic() - started, 3)
    text = output.read_text(encoding="utf-8", errors="replace")
    # Require the test really ran and GTest recorded exactly one successful test.
    passed = (not timed_out and rc == 0 and f"[ RUN      ] {name}" in text
              and "[  PASSED  ] 1 test." in text)
    row = {"test": name, "exit": rc, "elapsed_s": elapsed, "timed_out": timed_out,
           "trace_pids": trace, "passed": passed, "deadline_s": limit}
    print(json.dumps(row), flush=True)
    if not passed or trace:
        print(f"--- {prefix.name}: exit={rc}, elapsed={elapsed}s ---\n{text}", flush=True)
        for stack in sorted(prefix.parent.glob(prefix.name + "-pid*.stack.txt")):
            print(f"--- {stack.name} ---\n{stack.read_text(errors='replace')}", flush=True)
    return row


def stress(args):
    if not (0 <= args.shard < args.shards and args.repeat > 0):
        raise ValueError("Invalid signal stress shard")
    root = args.root.resolve()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    binary = root / "bin" / TEST_BIN
    env = dict(os.environ, LD_LIBRARY_PATH=str(root / "lib64"))
    names = case_names(binary, env)
    (output / "cases.json").write_text(json.dumps(names, indent=2) + "\n")
    rows = []
    for iteration in range(args.shard, args.repeat, args.shards):
        for name in names:
            prefix = output / f"round-{iteration + 1:02d}-{name}"
            row = run_case(binary, env, name, prefix)
            rows.append(dict(row, round=iteration + 1))
            (output / "results.json").write_text(json.dumps(rows, indent=2) + "\n")
    expected = len(range(args.shard, args.repeat, args.shards)) * len(names)
    passed = sum(row["passed"] for row in rows)
    print(f"Shard {args.shard}: {passed}/{expected} signal cases passed; "
          f"{sum(bool(row['trace_pids']) for row in rows)} long-running cases captured.")
    return 0 if len(rows) == expected and passed == expected else 1


def summarize(directory, output):
    rows = []
    missing = []
    case_lists = []
    for shard in range(5):
        path = directory / f"signal-stress-{shard}" / "results.json"
        cases = path.with_name("cases.json")
        if not path.is_file() or not cases.is_file():
            missing.append(shard)
            continue
        case_lists.append(set(json.loads(cases.read_text())))
        rows.extend(json.loads(path.read_text()))
    names = set.union(*case_lists) if case_lists else set()
    disagree = any(case_set != names for case_set in case_lists)
    pairs = [(row["round"], row["test"]) for row in rows]
    expected = {(iteration, name) for iteration in range(1, 51) for name in names}
    absent = sorted(expected - set(pairs))
    failed = [row for row in rows if not row["passed"]]
    result = {"tests": sorted(names), "observed": len(rows), "expected": len(expected),
              "missing_shards": missing, "disagreeing_case_lists": disagree, "missing_cases": absent,
              "duplicate_count": len(pairs) - len(set(pairs)),
              "failed": failed, "traced": [row for row in rows if row["trace_pids"]]}
    output.write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2))
    return 0 if names and not missing and not disagree and not absent and not failed and len(rows) == len(expected) else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="action", required=True)
    p = sub.add_parser("pack")
    p.add_argument("top", type=Path)
    p.add_argument("destination", type=Path)
    p = sub.add_parser("stress")
    p.add_argument("root", type=Path)
    p.add_argument("output", type=Path)
    p.add_argument("--repeat", type=int, default=50)
    p.add_argument("--shard", type=int, required=True)
    p.add_argument("--shards", type=int, required=True)
    p = sub.add_parser("summarize")
    p.add_argument("directory", type=Path)
    p.add_argument("output", type=Path)
    args = parser.parse_args()
    if args.action == "summarize":
        return summarize(args.directory, args.output)
    if args.action == "pack":
        pack(args.top.resolve(), args.destination.resolve())
        return 0
    return stress(args)


if __name__ == "__main__":
    sys.exit(main())
