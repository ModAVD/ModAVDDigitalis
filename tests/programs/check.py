#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Independent ARM64 syscall observations, subitem coverage, exact known failures."""
import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import resource
import signal
import select
import stat
import shlex
import struct
import subprocess
import sys
import tempfile
import time

MODES = ("interpret-only", "lite-translate-or-interpret", "two-gear")
HERE = Path(__file__).resolve().parent
# Native ARM runs these cases once more with a wrong input, see d13_negative.py.
CONTROLLED = ("d13-", "s2-", "last-")
# May end early at one exact record, like the smc- cases that declare a deadline.
STAGED = ("s2-handler-jump-out", "s2-syscall-jump-out", "s2-fault-jump-out")
LOCK_START = 0x100000005
REQUEUE_GROUPS = ("futex-requeue", "futex-cmp-requeue")
QUEUE_GROUPS = REQUEUE_GROUPS + ("futex-wake-op-queued",)
# What has to be installed for hot code in each mode. The interpreter reads
# the code again every time, and native ARM has no translation at all.
SMC_TIERS = {"native": None, "interpret-only": None,
             "lite-translate-or-interpret": "lite", "two-gear": "heavy"}


def d13_module(name="d13_negative"):
    from importlib.util import module_from_spec, spec_from_file_location
    info = spec_from_file_location(name, HERE / (name + ".py"))
    mod = module_from_spec(info)
    info.loader.exec_module(mod)
    return mod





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
    # These two custom wrappers currently return ENOSYS unconditionally. Verify
    # their actual pinned+patched bodies, not just the wrapper's switch entry.
    stubs = {"execveat": "syscall_emulation.cc", "epoll_pwait2": "epoll_emulation.cc"}
    unimplemented = set()
    for name, file in stubs.items():
        src = header.with_name(file).read_text()
        body = re.search(rf"RunGuestSyscall___NR_{name}\([^{{]*\)\s*\{{([^{{}}]*)\}}", src)
        if body and "errno = ENOSYS;" in body[1] and "return -1;" in body[1] and not re.search(
                r"\breturn (?:syscall|[A-Za-z_]\w*)\(", body[1]):
            unimplemented.add(name)
    rows = []
    for pos, case in enumerate(cases):
        nr, name = int(case[1]), case[2]
        stop = cases[pos + 1].start() if pos + 1 < len(cases) else text.index("default:", case.end())
        block = text[case.end():stop]
        unsupported = f'TRACE("unsupported syscall __NR_{name}");' in block
        if unsupported and ("errno = ENOSYS;" not in block or "return -1;" not in block):
            raise ValueError(f"Unrecognized unsupported branch: {name}")
        if not unsupported and not re.search(r"\breturn (?:syscall|RunGuestSyscall___NR_\w+)\(", block):
            raise ValueError(f"Unrecognized forwarding branch: {name}")
        status = "unimplemented" if name in unimplemented else "unsupported" if unsupported else "supported"
        rows.append({"nr": nr, "name": name, "status": status})
    if len({r["nr"] for r in rows}) != len(rows) or len({r["name"] for r in rows}) != len(rows):
        raise ValueError("Duplicate syscall name or number")
    write_json(output, sorted(rows, key=lambda row: row["nr"]))
    print(f"Generated syscall inventory: {len(rows)} entries; "
          + ", ".join(f"{sum(r['status']==s for r in rows)} {s}"
                      for s in ("supported", "unsupported", "unimplemented")))


def read_names(path):
    names = [line.strip() for line in path.read_text().splitlines()
             if line.strip() and not line.startswith("#")]
    if len(names) != len(set(names)):
        raise ValueError(f"Duplicate items in {path}")
    return set(names)


def record_key(row):
    return row["group"], row["nr"], row["case"], row["thread"], row["round"]


def exit_value(g):
    return g["expected_exit"]


def warmed_litmus_requirements(spec):
    groups = spec.get("required_litmus_kernels", {})
    if not isinstance(groups, dict):
        raise ValueError("Invalid warmed litmus requirements")
    names = {name for name in spec.get("cases", {}) if name.startswith("litmus-") and name.endswith("-warmed")}
    if set(groups) != names:
        raise ValueError("Every warmed litmus case must declare its exact memory kernels")
    for name, kernels in groups.items():
        if (not isinstance(kernels, list) or not kernels or len(kernels) != len(set(kernels)) or
                any(not isinstance(k, str) or not re.fullmatch(r"b6_[a-z0-9_]+", k) for k in kernels)):
            raise ValueError(f"Invalid warmed litmus kernels: {name}")
    return groups


def code_rewrite_requirements(spec):
    groups = spec.get("required_code_rewrite_groups", [])
    expected = ["memory-code-warmed-rewrite"] if "memory-code-warmed-rewrite" in spec.get("cases", {}) else []
    if groups != expected:
        raise ValueError("Missing or invalid owned code rewrite proof requirement")
    return set(groups)


def smc_requirements(spec):
    """Every code-rewriting case names the hot spans to prove and its stale values.

    gates: length in bytes of the span proven at each gate. stale: records whose
    value before the rewrite is known; expected_spec refuses a case that would
    accept one, since it could not tell an IC IVAU that does nothing.
    distinct_addresses: each gate proves code at an address of its own. Needed
    where other code ran between the gates: at a shared address its translation
    would pass for one of the code at the second gate.
    """
    groups = spec.get("required_smc_proofs", {})
    names = {name for name in spec.get("cases", {}) if name.startswith("smc-")}
    if not isinstance(groups, dict) or set(groups) != names:
        raise ValueError("Every code-rewriting case must declare its installed-code proof")
    for name, item in groups.items():
        if (not isinstance(item, dict) or set(item) - {"distinct_addresses"} != {"gates", "stale"} or
                item.get("distinct_addresses", True) is not True or
                not isinstance(item["gates"], list) or not 1 <= len(item["gates"]) <= 2 or
                any(type(n) is not int or n % 4 or not 8 <= n <= 64 for n in item["gates"]) or
                not isinstance(item["stale"], list) or not item["stale"] or
                any(not isinstance(row, dict) or set(row) != {"record", "value"} or
                    type(row["value"]) is not int or not isinstance(row["record"], list) or
                    len(row["record"]) != 4 for row in item["stale"])):
            raise ValueError(f"Invalid code-rewriting proof requirement: {name}")
    return groups


def spec_records(spec):
    """Expand only the extra ordered SB scores into ordinary exact rows.

    This keeps the committed spec small while still requiring all three
    actual observations of every round in compare, aggregate and BASE.
    The original 512 literal per-round rows are retained unchanged.
    """
    yield from spec["records"]
    extra = spec.get("ordered_sb_additional_rounds", {})
    allowed = {"litmus-sb-dmb-warmed", "litmus-sb-ldar-stlr-warmed"}
    if not isinstance(extra, dict) or set(extra) - allowed:
        raise ValueError("Unexpected additional ordered SB scoring group")
    for group, last in extra.items():
        if type(last) is not int or not 16384 <= last <= 32768:
            raise ValueError("Additional ordered SB score must remain within the reviewed bound")
        templates = [row for row in spec["records"]
                     if row["group"] == group and row.get("round") == 512
                     and row.get("thread") == 0]
        if (len(templates) != 3 or
                {(row["nr"], row["case"]) for row in templates} !=
                {(220, 200), (220, 202), (220, 203)}):
            raise ValueError(f"Missing original ordered SB criteria: {group}")
        for rnd in range(513, last + 1):
            for row in templates:
                if not row["label"].endswith("/r512"):
                    raise ValueError(f"Invalid original ordered SB label: {row['label']}")
                yield dict(row, round=rnd, label=row["label"][:-3] + str(rnd))



def expected_spec(spec_path, inventory_path):
    spec = read_json(spec_path)
    warmed = warmed_litmus_requirements(spec)
    code_rewrite_requirements(spec)
    smc = smc_requirements(spec)
    syscalls = {r["name"]: r for r in read_json(inventory_path)}
    records, groups = {}, {}
    catalog = read_json(HERE / "syscall-subitems.json")
    catalog_items = read_names(HERE / "features.txt")
    for name, items in catalog.items():
        if name not in syscalls or syscalls[name]["status"] != "supported":
            raise ValueError(f"Unexpected subitem parent {name}")
        if not items or len(set(items)) != len(items) or any(
                not s.startswith(f"syscall/{name}/") for s in items):
            raise ValueError(f"Invalid syscall subitems for {name}")
        catalog_items.update(items)
    for name, case in spec["cases"].items():
        if not re.fullmatch(r"[a-z0-9][a-z0-9_-]*", name):
            raise ValueError(f"Invalid named case {name}")
        argument = case["argument"]
        cat = case["category"]
        if not isinstance(argument, str) or not re.fullmatch(r"[a-zA-Z0-9_-]{1,80}", argument):
            raise ValueError(f"Invalid case argument {name}")
        if cat not in ("syscalls", "signals", "threads-process-memory-order",
                       "self-modifying-code", "real-programs"):
            raise ValueError(f"Unknown category {cat}")
        expected = case["exit"]
        if (set(expected) == {"code"} and type(expected["code"]) is int
                and 0 <= expected["code"] <= 255):
            rc = expected["code"]
        elif (set(expected) == {"signal"} and type(expected["signal"]) is int
              and 1 <= expected["signal"] <= 64):
            rc = -expected["signal"]
        else:
            raise ValueError(f"Invalid per-case exit expectation {name}: {expected}")
        covered = case["covers"]
        covered_exit = case["covers_exit"]
        if (not covered or len(set(covered)) != len(covered) or
                len(set(covered_exit)) != len(covered_exit) or
                not set(covered_exit) <= set(covered) <= catalog_items):
            raise ValueError(f"Invalid coverage declaration {name}")
        if "timeout" in case and (name not in smc and name not in STAGED or type(case["timeout"]) is not int
                                  or not 5 <= case["timeout"] <= 60):
            raise ValueError(f"Invalid deadline {name}")
        groups[name] = dict(case, expected_exit=rc, rows=[], litmus_kernels=warmed.get(name, []),
                            smc=smc.get(name))
    if not groups or len({g["argument"] for g in groups.values()}) != len(groups):
        raise ValueError("Missing or duplicate case argument")
    labels = set()
    for row in spec_records(spec):
        key = record_key(row)
        name = row["group"]
        ent = syscalls.get(row["syscall"])
        label = row["label"]
        if (name not in groups or key in records or not ent or ent["status"] != "supported"
                or ent["nr"] != key[1] or label in labels or
                not re.fullmatch(r"[a-zA-Z0-9_/.-]+", label) or
                any(type(x) is not int or not 0 <= x < (1 << 32) for x in key[1:])):
            raise ValueError(f"Invalid or duplicate expected record: {row}")
        if (not row["covers"] or len(set(row["covers"])) != len(row["covers"])
                or not set(row["covers"]) <= set(groups[name]["covers"])):
            raise ValueError(f"Unregistered subitem {row}")
        val = row["expected"]
        if isinstance(val, str): val = int(val, 0)
        if not isinstance(val, (dict, int)):
            raise ValueError(f"Invalid expected value: {row}")
        labels.add(label)
        records[key] = dict(row, expected=val)
        groups[name]["rows"].append(key)
    def check_references(value, key):
        if not isinstance(value, dict): return
        if set(value) == {"relation"}:
            target = (key[0], *value["relation"]["record"])
            if target == key or target not in records:
                raise ValueError(f"Unresolved or self-referential observation {key}")
        if set(value) == {"iriw_ordered_second_pair"}:
            target = (key[0], *value["iriw_ordered_second_pair"])
            if (key[0] not in ("litmus-iriw-dmb", "litmus-iriw-ldar-stlr",
                                   "litmus-iriw-dmb-warmed", "litmus-iriw-ldar-stlr-warmed") or
                    key[1:4] != (220, 201, 0) or
                    target != (key[0], 220, 200, 0, key[4]) or target not in records):
                raise ValueError(f"Invalid IRIW opposite reader reference {key}")
        if set(value) == {"all_of"}:
            for criterion in value["all_of"]: check_references(criterion, key)
    for key, row in records.items():
        check_references(row["expected"], key)
    for name, requirement in smc.items():
        for stale in requirement["stale"]:
            row = records.get((name, *stale["record"]))
            if row is None or type(row["expected"]) is not int or row["expected"] == stale["value"]:
                raise ValueError(f"{name} cannot tell a stale translation at {stale['record']}")
    for name, g in groups.items():
        observed = set(g["covers_exit"])
        for key in g["rows"]: observed.update(records[key]["covers"])
        if observed != set(g["covers"]):
            raise ValueError(f"Unobserved declared subitem in {name}")
    if set(spec["heavy_groups"]) - groups.keys():
        raise ValueError("Missing selected heavy cases")
    return records, None, syscalls, groups, catalog, set(spec["heavy_groups"])


def select_groups(groups, category):
    if category is None:
        return groups
    selected = {name: g for name, g in groups.items() if g["category"] == category}
    if not selected:
        raise ValueError(f"Unknown or empty category {category}")
    return selected


def criterion_text(value):
    return str(value) if isinstance(value, int) else json.dumps(
        value, separators=(",", ":"), sort_keys=True)


def known_expected_text(row, resolved):
    # This one ordinary alias result has an independently identified ELF
    # address that can change across builds. Pin the exact symbolic
    # reference, resolved separately by the native/actual oracle, and the
    # observed raw zero only. No generic dynamic-value allowance.
    if (row["label"] == "signal-altstack-alias-owned/sigaltstack/359/t0/r0" and
            row["expected"] == {"host_value": "symbol:b3_alt_stack"} and
            type(resolved) is int and resolved > 0):
        return criterion_text(row["expected"])
    return criterion_text(resolved)


def known_failures(records, groups):
    known = {}
    valid = {r["label"] for r in records.values()} | {"@exit/" + name for name in groups}
    for line in (HERE / "known-failures.txt").read_text().splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        name, mode, wanted, actual, reason = line.split(maxsplit=4)
        if name not in valid or mode not in MODES or (name, mode) in known:
            raise ValueError(f"Invalid/duplicate known failure {name} {mode}")
        try:
            expected = json.loads(wanted)
            if not isinstance(expected, (dict, int)) or criterion_text(expected) != wanted:
                raise ValueError("noncanonical expected predicate")
        except (ValueError, TypeError) as error:
            raise ValueError(f"Invalid known expected value for {name}: {error}") from error
        if not re.fullmatch(r"(?:(?:exit:)?-?\d+|guest-signal:\d+@0x[0-9a-f]+/(?:timeout:\d+s|exit:-\d+)|"
                            r"(?:stalled:\d+s|crashed:\d+)@\d+(?:\.\d+){3})", actual):
            raise ValueError(f"Known failure must pin an exact numeric value, exit, or verified guest fault: {line}")
        known[name, mode] = (wanted, actual, reason)
    return known

def stat_oracle(path, follow_symlinks=True):
    st = os.stat(path, follow_symlinks=follow_symlinks)
    fields = {k: getattr(st, "st_" + k) for k in
              ("dev", "ino", "mode", "nlink", "uid", "gid", "rdev", "size", "blksize", "blocks")}
    for name in ("atime", "mtime", "ctime"):
        sec, nsec = divmod(getattr(st, "st_" + name + "_ns"), 10**9)
        fields[f"{name}_sec"] = sec
        fields[f"{name}_nsec"] = nsec
    return {k: v - (1 << 64) if v >= (1 << 63) else v for k, v in fields.items()}


def flag_baselines(work, group):
    flags = {}
    def get(label, path, bits, set_nonblock=False):
        fd = os.open(path, bits)
        try:
            if set_nonblock: fcntl.fcntl(fd, fcntl.F_SETFL, os.O_NONBLOCK)
            flags[label] = fcntl.fcntl(fd, fcntl.F_GETFL)
        finally:
            os.close(fd)
    if group == "fcntl":
        get("file-rdonly", work / "fixture", os.O_RDONLY)
        get("file-nonblock", work / "fixture", os.O_RDONLY, True)
        read, write = os.pipe2(os.O_CLOEXEC | os.O_NONBLOCK)
        try:
            flags["pipe-read"] = fcntl.fcntl(read, fcntl.F_GETFL)
            flags["pipe-write"] = fcntl.fcntl(write, fcntl.F_GETFL)
        finally:
            os.close(read); os.close(write)
    elif group == "fcntl-1":
        get("file-direct", work / "fixture", os.O_RDONLY | os.O_DIRECT)
        get("directory", work / "subdir", os.O_RDONLY | os.O_DIRECTORY)
        get("file-nofollow", work / "fixture", os.O_RDONLY | os.O_NOFOLLOW)
        get("file-largefile", work / "fixture", os.O_RDONLY | 0o400000)
    return flags


def b7_signed(value):
    return value - (1 << 64) if value >= (1 << 63) else value


def b7_prepare(work, group, mode, oracle):
    """Independent host references for ordinary disposable file fixtures."""
    values = oracle["values"]
    sparse = work / "b7-sparse"
    if group in ("file-stat-sparse", "file-sparse-offset-seek"):
        fd = os.open(sparse, os.O_CREAT | os.O_EXCL | os.O_RDWR, 0o640)
        try:
            os.pwrite(fd, b"start123", 0)
            os.pwrite(fd, b"large123", 0x100001000)
            os.fsync(fd)
            if group == "file-sparse-offset-seek":
                values["b7-seek-data"] = os.lseek(fd, 0, os.SEEK_DATA)
                values["b7-seek-hole"] = os.lseek(fd, 0, os.SEEK_HOLE)
        finally:
            os.close(fd)
        os.utime(sparse, ns=(1600000021123456789, 1600000021987654321))
    targets = {"file-stat-directory": (work / "subdir", True),
               "file-stat-symlink": (work / "link", False),
               "file-stat-sparse": (sparse, True),
               "file-stat-empty-path": (work / "fixture", True),
               "file-stat-nofollow": (work / "link", False),
               "file-stat-noautomount": (work / "fixture", True),
               "file-stat-dirfd": (work / "subdir" / "entry", True)}
    if group in targets:
        target, follow = targets[group]
        # Fixed nanosecond values; actual filesystem IDs and remaining
        # fields come from the same inode separately on each runner.
        os.utime(target, ns=(1600000022123456789, 1600000022987654321),
                 follow_symlinks=follow)
        oracle["stat"]["b7-target"] = stat_oracle(target, follow)
    if group in ("memory-owned-file-offset", "memory-shared-sync"):
        page = os.sysconf("SC_PAGESIZE")
        pages = bytearray(2 * page)
        pages[:8], pages[page-8:page] = b"page0001", b"tail0001"
        pages[page:page+8], pages[-8:] = b"page0002", b"tail0002"
        (work / "b7-pages").write_bytes(pages)
    if group in ("file-pipe-partial-write", "file-pipe-interrupted-write"):
        page = os.sysconf("SC_PAGESIZE")
        (work / "host-pagesize").write_bytes(struct.pack("<Q", page))
        values["page-size"] = page
    if group == "file-cwd-relative-directory":
        for tag, path in (("root", work), ("sub", work / "subdir")):
            raw = os.fsencode(path.resolve()) + b"\0"
            if len(raw) > 256:
                raise ValueError("Own cwd fixture exceeds its exact buffer")
            values[f"b7-cwd-{tag}-size"] = len(raw)
            raw = raw.ljust(256, b"\0")
            for idx, (chunk,) in enumerate(struct.iter_unpack("<q", raw)):
                values[f"b7-cwd-{tag}-{idx}"] = chunk
    if group == "file-dirent-ordinary":
        # Linux getdents64 uses the same fixed-width entry fields on our two
        # hosted architectures. Read an independent directory descriptor of
        # the same disposable directory; preserve the real opaque d_off.
        import ctypes
        machine = os.uname().machine
        nr = {"aarch64": 61, "x86_64": 217}.get(machine)
        if nr is None:
            raise ValueError("No independent host dirent ABI for " + machine)
        libc = ctypes.CDLL(None, use_errno=True)
        libc.syscall.restype = ctypes.c_long
        buf = ctypes.create_string_buffer(512)
        fd = os.open(work / "subdir", os.O_RDONLY | os.O_DIRECTORY)
        try:
            size = libc.syscall(ctypes.c_long(nr), ctypes.c_int(fd), ctypes.byref(buf), ctypes.c_uint(512))
            if size <= 0 or size > 512:
                raise ValueError("Independent host directory read failed")
            raw = buf.raw[:size]
            if libc.syscall(ctypes.c_long(nr), ctypes.c_int(fd), ctypes.byref(buf), ctypes.c_uint(512)) != 0:
                raise ValueError("Independent directory unexpectedly has more entries")
        finally:
            os.close(fd)
        values["b7-dir-bytes"] = size
        pos, count, names = 0, 0, set()
        while pos < size:
            ino, off, reclen, dtype = struct.unpack_from("<QqHB", raw, pos)
            if reclen < 20 or pos + reclen > size:
                raise ValueError("Invalid host directory entry length")
            name = raw[pos+19:pos+reclen].split(b"\0", 1)[0]
            if name not in (b".", b"..", b"entry") or name in names:
                raise ValueError("Unexpected own directory entry")
            names.add(name)
            count += 1
            for key, value in (("ino", b7_signed(ino)), ("off", off), ("reclen", reclen),
                               ("type", dtype), ("length", len(name)),
                               ("name", int.from_bytes(name, "little"))):
                values[f"b7-dir-{count}-{key}"] = value
            pos += reclen
        if names != {b".", b"..", b"entry"} or pos != size:
            raise ValueError("Independent own directory incomplete")
    if group == "file-owned-path-operations":
        values["b7-original-ino"] = stat_oracle(work / "fixture")["ino"]
    if group == "file-ordinary-path-errors-and-umask":
        # Return the actual inherited mask and immediately restore it before
        # launching the owned probe. No change persists outside this case.
        old = os.umask(0)
        os.umask(old)
        values["b7-umask"] = old
    if group in ("futex-interrupted-owned", "process-shared-thread-resources",
                 "file-ordinary-owner-notify", "signal-self-nodefer",
                 "signal-self-resethand", "signal-onstack-with-disabled-alt",
                 "file-pipe-interrupted-write"):
        oracle["host-pid-fixture"] = True
    if group == "memory-code-warmed-rewrite":
        oracle["code-rewrite-mode"] = mode

B8_CLOCK_IDS = (0, 4, 5, 6, 7)
B8_GROUP_SLOTS = 32


def b8_prepare(group, oracle):
    """Independent host baselines for ordinary own-process values."""
    values = oracle["values"]
    if group == "b8-clock-queries":
        oracle["b8-clock-ids"] = list(B8_CLOCK_IDS)
        for clock in B8_CLOCK_IDS:
            resolution = round(time.clock_getres(clock) * 10**9)
            sec, ns = divmod(resolution, 10**9)
            values[f"b8-clock-{clock}-res-sec"] = sec
            values[f"b8-clock-{clock}-res-ns"] = ns
    if group == "b8-identity-queries":
        for tag, identities in (("uid", os.getresuid()), ("gid", os.getresgid())):
            for index, value in enumerate(identities):
                values[f"b8-{tag}-{index}"] = value
        groups = os.getgroups()
        if len(groups) > B8_GROUP_SLOTS:
            raise ValueError("Host supplementary group count exceeds ordinary fixture capacity")
        values["b8-group-count"] = len(groups)
        for index in range(B8_GROUP_SLOTS):
            values[f"b8-group-{index}"] = groups[index] if index < len(groups) else 0xffffffff
    if group == "b8-limits-scheduler":
        for index, limit in enumerate((resource.RLIMIT_NOFILE, resource.RLIMIT_STACK)):
            soft, hard = resource.getrlimit(limit)
            values[f"b8-limit-{index}-soft"] = soft
            values[f"b8-limit-{index}-hard"] = hard
        values["b8-priority"] = 20 - os.getpriority(os.PRIO_PROCESS, 0)
        values["b8-scheduler"] = os.sched_getscheduler(0)
        values["b8-sched-param"] = os.sched_getparam(0).sched_priority
        for policy in (0, 1, 2):
            values[f"b8-sched-min-{policy}"] = os.sched_get_priority_min(policy)
            values[f"b8-sched-max-{policy}"] = os.sched_get_priority_max(policy)


def b8_clock_bound(oracle, side):
    values = oracle["values"]
    for clock in oracle.get("b8-clock-ids", []):

        ns = time.clock_gettime_ns(clock)
        values[f"b8-clock-{clock}-{side}-ns"] = ns
        values[f"b8-clock-{clock}-{side}-sec"] = ns // 10**9
        if clock == 0:
            values[f"b8-wall-{side}-us"] = ns // 1000

def prepare(work, group, mode):
    file = work / "fixture"
    stat_fixture = group in ("fstat", "newfstatat")
    file.write_bytes(b"0123456789abcdefghi" if stat_fixture else b"abcdefg!")
    if stat_fixture:
        # A regular 19-byte file is deliberately not its 512-byte block count.
        # Owner may select a supplementary group without privilege; use distinct IDs.
        gid = next((g for g in (*os.getgroups(), os.getgid()) if g != os.getuid()), None)
        if gid is None: raise ValueError("stat fixture needs a group distinct from UID")
        os.chown(file, -1, gid)
    file.chmod(0o640)
    os.utime(file, ns=(1600000000123456789, 1600000001987654321))
    (work / "link").symlink_to("fixture")
    (work / "subdir").mkdir()
    (work / "subdir" / "entry").write_bytes(b"subfile!")
    oracle = {"stat": {"fixture": stat_oracle(file), "devnull": stat_oracle("/dev/null")},
              "values": {}, "flags": {}}
    if stat_fixture:
        st = oracle["stat"]["fixture"]
        if st["size"] == st["blocks"] or st["uid"] == st["gid"]:
            raise ValueError("stat fixture does not distinguish size/blocks or UID/GID")
        print(f"{mode} {group} discriminating stat oracle: "
              f"size={st['size']}, blocks={st['blocks']}, uid={st['uid']}, gid={st['gid']}")
    lock = None
    if mode == "native":
        oracle["flags"] = flag_baselines(work, group)
    if group in ("fcntl-2", "fcntl-3"):
        lock = os.open(file, os.O_RDWR | os.O_CLOEXEC)
        fcntl.lockf(lock, fcntl.LOCK_EX | fcntl.LOCK_NB, 17, LOCK_START, os.SEEK_SET)
        oracle["values"]["lock-owner"] = os.getpid()
    if group == "fcntl-4":
        read, write = os.pipe2(os.O_NONBLOCK)
        try:
            oracle["values"]["pipe-size"] = fcntl.fcntl(read, fcntl.F_GETPIPE_SZ)
            oracle["values"]["pipe-resize"] = fcntl.fcntl(read, fcntl.F_SETPIPE_SZ, 4096)
            oracle["values"]["pipe-after-resize"] = fcntl.fcntl(read, fcntl.F_GETPIPE_SZ)
        finally:
            os.close(read); os.close(write)
    # Each invocation uses the actual child PID and runner's inherited affinity;
    # neither identity is compared across unrelated machines.
    oracle["values"]["parent-pid"] = os.getpid()
    oracle["sets"] = {"allowed-cpus": sorted(os.sched_getaffinity(0))}
    oracle["values"]["uid"] = os.getuid()
    if group == "d13-own-identity":
        # A regular fixture owned by this unprivileged invocation only.
        # Start from the effective group, not a possibly setgid directory.
        gid = os.getegid()
        alternate = next((g for g in sorted(os.getgroups()) if g != gid), gid)
        os.chown(file, -1, gid)
        oracle["stat"]["fixture"] = stat_oracle(file)
        if oracle["stat"]["fixture"]["gid"] != gid:
            raise ValueError("D13 owner fixture has the wrong starting group")
        (work / "d13-owner-gid").write_bytes(struct.pack("<Q", alternate))
        oracle["values"].update({"d13-uid": os.getuid(), "d13-euid": os.geteuid(),
                                 "d13-gid": os.getgid(), "d13-egid": gid,
                                 "d13-owner-target-gid": alternate})
        oracle["d13-ownership-fixture"] = ("alternate-group-and-restore" if alternate != gid
                                            else "same-group-return-only")
        print(f"{mode} {group}: ownership scope={oracle['d13-ownership-fixture']}", flush=True)
    if group == "d13-owned-limits":
        oracle["d13-tai"] = True
    if group in ("d13-wait-epoll", "d13-wait-suspend"):
        oracle["d13-wait"] = group
    if group in ("d13-mapped-data", "d13-private-data-pages", "d13-owned-maps",
                 "d13-page-shapes", "d13-plain-path-and-pipe"):
        (work / "host-pagesize").write_bytes(struct.pack("<Q", os.sysconf("SC_PAGESIZE")))
    if group == "allowed-cpu":
        candidates = [cpu for cpu in oracle["sets"]["allowed-cpus"] if cpu != 0]
        if not candidates:
            raise ValueError("getcpu fixture requires an allowed nonzero CPU")
        oracle["values"]["pinned-cpu"] = candidates[-1]
    if group.startswith(("memory-", "smc-")) or group == "signal-segv-owned":
        page_size = os.sysconf("SC_PAGESIZE")
        (work / "host-pagesize").write_bytes(struct.pack("<Q", page_size))
        oracle["values"]["page-size"] = page_size
    if group in ("signal-context", "signal-nested", "signal-actions", "signal-registers-all", "futex-pi",
                 "signal-mask-owned-extended", "signal-altstack-nested-owned", "signal-realtime-owned"):
        oracle["host-pid-fixture"] = True
    if group in ("signal-interrupt", "signal-restart-read"):
        oracle["blocked-read-interrupt"] = True
    if group == "signal-hot":
        oracle["hot-signal-mode"] = mode
    if group == "exec-host-fixture":
        target = work / "exec-target"
        # Replacement shell receives the actual guest argv and environment.
        # Record header (execve/1), eight actual argv bytes, then thread/round.
        target.write_text(
            "#!/bin/sh\n"
            'test "$B2_MARKER" = from-guest || exit 78\n'
            'test "${#1}" = 8 || exit 79\n'
            "printf '\\335\\000\\000\\000\\001\\000\\000\\000'\n"
            'printf "%s" "$1"\n'
            "printf '\\000\\000\\000\\000\\000\\000\\000\\000'\n"
            "exit 52\n", encoding="ascii")
        target.chmod(0o700)
    b7_prepare(work, group, mode, oracle)
    b8_prepare(group, oracle)
    return oracle, lock

def prepare_case(work, group, mode, probe):
    oracle, lock = prepare(work, group, mode)
    if group.startswith("s2-"):
        d13_module("s2_fixture").prepare(work, group, oracle, probe, stat_oracle)
    if group.startswith("last-"):
        d13_module("last_fixture").prepare(work, group, oracle, probe, stat_oracle)
    return oracle, lock


def case_receipt(work, group):
    return d13_module("s2_fixture").receipt(work, group) if group.startswith("s2-") else None


def second_cpu(oracle):
    """The second pin is a different nonzero member of the actual affinity."""
    allowed = oracle["sets"]["allowed-cpus"]
    candidates = [cpu for cpu in allowed if cpu != 0]
    return candidates[-2] if len(allowed) > 2 and len(candidates) >= 2 else None


def secondary_cpu_receipt(entry, directory):
    receipt = dict(entry.get("secondary_cpu") or {})
    pin = second_cpu(entry["oracle"])
    if pin is not None:
        try:
            raw, errors = transcript(directory / "allowed-cpu-secondary.bin")
            receipt["records"] = [raw.get((168, number, 0, 0)) for number in (1, 2)]
            if set(raw) != {(168, 1, 0, 0), (168, 2, 0, 0)}:
                errors.append("secondary getcpu transcript has unexpected or missing records")
            receipt["transcript_errors"] = errors
        except (OSError, ValueError) as error:
            receipt["transcript_errors"] = [str(error)]
    return receipt


def secondary_cpu_errors(oracle, receipt):
    try:
        pin = second_cpu(oracle)
        if pin is None:
            return [] if receipt == {"status": "unavailable"} else ["missing explicit secondary affinity skip"]
        if (receipt.get("status") != "run" or receipt.get("pinned") != pin or
                pin == oracle["values"]["pinned-cpu"] or pin == 0 or
                receipt.get("returncode") != 37 or receipt.get("execution_error") is not None or
                receipt.get("transcript_errors") != [] or receipt.get("records") != [0, pin]):
            return [f"second independently pinned getcpu expected [0, {pin}], observed {receipt}"]
        return []
    except (KeyError, TypeError, ValueError, IndexError) as error:
        return [f"invalid secondary affinity proof: {error}"]


def probe_symbols(probe, litmus_kernels=()):
    mandatory = {"svc_site", "b3_context_after", "b3_ill_site", "b3_ill_after",
              "b3_alt_stack", "b3_context_handler", "b3_legacy_handler",
              "b4_fault_site", "b4_hot_begin", "b4_hot_end", "b7_wait_handler"}
    wanted = mandatory | {name for k in litmus_kernels for name in (k, k + "_ops_end")}
    if litmus_kernels:
        wanted |= {f"b{batch}_{word}" for batch in (5, 6) for word in ("x", "y", "results", "epoch")}
    symbols = {}
    for line in subprocess.check_output(["readelf", "-sW", probe], text=True).splitlines():
        parts = line.split()
        if parts and parts[-1] in wanted:
            symbols[parts[-1]] = int(parts[1], 16)
    if not mandatory <= symbols.keys():
        raise ValueError(f"Missing probe ELF symbols: {sorted(mandatory-symbols.keys())}")
    # Missing optional warmed-case symbols fail only the warmed-case proof.
    values = {"symbol:" + name: address for name, address in symbols.items()}
    values["altstack-last"] = symbols["b3_alt_stack"] + 65535
    values["hot-last-delta"] = symbols["b4_hot_end"] - symbols["b4_hot_begin"] - 4
    return symbols["svc_site"], values


def deliver_blocked_read_signal(proc, work, oracle):
    """Hosted-only fixture: signal our own child after a real blocked read.

    The guest publishes the local pipe descriptor, not a process ID. Read
    /proc for our Popen PID and require the actual host syscall, matching fd
    and sleeping state. Only then deliver an ordinary SIGUSR1 to that PID.
    """
    deadline = time.monotonic() + 10
    ready = work / "interrupt-ready"
    last = None
    read_nr = 63 if os.uname().machine == "aarch64" else 0
    while time.monotonic() < deadline and proc.poll() is None:
        try:
            if ready.stat().st_size != 8:
                time.sleep(0.005)
                continue
            fd, = struct.unpack("<q", ready.read_bytes())
            task = Path(f"/proc/{proc.pid}/task/{proc.pid}")
            syscall = (task / "syscall").read_text().split()
            status = (task / "status").read_text().splitlines()
            state = next(line for line in status if line.startswith("State:"))
            wchan = (task / "wchan").read_text().strip()
            last = {"syscall": syscall, "state": state, "wchan": wchan, "fd": fd,
                    "pid": proc.pid, "read_nr": read_nr}
            if (len(syscall) >= 2 and syscall[0].isdigit() and
                    int(syscall[0]) == read_nr and int(syscall[1], 0) == fd and
                    state.split()[1] == "S"):
                oracle["interrupt-proof"] = last
                os.kill(proc.pid, signal.SIGUSR1)
                print("Independent blocked-read signal proof: " + json.dumps(last), flush=True)
                return
        except (FileNotFoundError, ProcessLookupError, ValueError, StopIteration):
            pass
        time.sleep(0.005)
    raise RuntimeError(f"No actual blocked-read evidence before delivering SIGUSR1: {last}")


def has_blocked_read_proof(oracle):
    if not isinstance(oracle, dict):
        return False
    proof = oracle.get("interrupt-proof") or {}
    try:
        syscall = proof["syscall"]
        return (proof["pid"] == oracle["values"]["pid"] and
                proof["read_nr"] in (0, 63) and int(syscall[0]) == proof["read_nr"] and
                int(syscall[1], 0) == proof["fd"] and proof["state"].split()[1] == "S")
    except (KeyError, IndexError, TypeError, ValueError):
        return False


def snapshot_timeout(proc, err):
    """Record process state before killing this invocation's own group."""
    receipt = {"pid": proc.pid}
    for key in ("status", "wchan"):
        try:
            raw = Path(f"/proc/{proc.pid}/{key}").read_text(errors="replace")
            if key == "status":
                raw = "\n".join(line for line in raw.splitlines()
                                if line.startswith(("Name:", "State:", "CoreDumping:", "Threads:")))
            receipt[key] = raw.strip()
        except OSError as error:
            receipt[key] = str(error)
    try:
        info = subprocess.run(["ps", "-L", "-p", str(proc.pid), "-o", "pid,tid,stat,time,wchan"],
                              capture_output=True, text=True, timeout=1, check=False)
        receipt["ps"] = info.stdout + info.stderr
    except (OSError, subprocess.TimeoutExpired) as error:
        receipt["ps"] = str(error)
    message = "Timeout pre-kill process state: " + json.dumps(receipt, sort_keys=True)
    err.write((message + "\n").encode())
    print(message, flush=True)
    return receipt


def kill_own_group(proc):
    # Popen always creates a new session for these guest invocations.
    try:
        os.killpg(proc.pid, signal.SIGKILL)
    except ProcessLookupError:
        pass


def main_thread_cpu_ticks(pid):
    """utime + stime of the main thread alone, without the runtime's other threads."""
    fields = Path(f"/proc/{pid}/task/{pid}/stat").read_text().rsplit(")", 1)[1].split()
    return int(fields[11]) + int(fields[12])


def wait_for_cpu_time(proc, until, ticks=5):
    """Wait until the main thread of our own Popen has run for this long from now on."""
    start = main_thread_cpu_ticks(proc.pid)
    while main_thread_cpu_ticks(proc.pid) < start + ticks:
        if proc.poll() is not None or time.monotonic() >= until:
            raise RuntimeError("own hot loop did not use the CPU after its marker")
        time.sleep(0.01)


def deliver_hot_signal(proc, work, oracle, profile_started):
    """Ordinary asynchronous SIGUSR1 to our own hot-loop Popen only."""
    mode = oracle["hot-signal-mode"]
    until = time.monotonic() + 10
    ready = work / "hot-ready"
    while not ready.is_file():
        if proc.poll() is not None or time.monotonic() >= until:
            raise RuntimeError("own hot-loop marker missing")
        time.sleep(0.01)
    # The marker is immediately followed by entering a local computation loop.
    # That takes CPU time, and the thread may not get a CPU for a while: do not
    # guess from the clock. The handler also returns the exact saved PC delta
    # against its symbols.
    wait_for_cpu_time(proc, until)
    proof = None
    if mode == "two-gear":
        path = Path(f"/data/local/tmp/perf-{proc.pid}.map")
        site = oracle["values"]["symbol:b4_hot_begin"]
        while time.monotonic() < until and proc.poll() is None:
            try:
                info = path.lstat()
            except FileNotFoundError:
                info = None
            if (info is not None and stat.S_ISREG(info.st_mode) and info.st_uid == os.getuid()
                    and info.st_mtime_ns >= profile_started):
                # Same private, freshly generated own-PID profiling receipt as
                # heavy_run. Never follow a symlink or change another owner's file.
                path.chmod(0o600)
                for line in path.read_text(errors="replace").splitlines():
                    m = re.search(r"heavy_0x([0-9a-f]+)\+(\d+)$", line)
                    if m and int(m[1], 16) <= site < int(m[1], 16)+int(m[2]):
                        proof = line
                        break
            if proof:
                break
            time.sleep(0.05)
        if not proof:
            raise RuntimeError("No installed heavy region covering owned hot loop")
    if proc.poll() is not None:
        raise RuntimeError("own hot-loop child exited before delivery")
    os.kill(proc.pid, signal.SIGUSR1)
    oracle["hot-signal-proof"] = {"pid": proc.pid, "marker": True, "heavy": proof}


def has_hot_signal_proof(oracle, mode):
    if not oracle:
        return False
    try:
        proof = oracle["hot-signal-proof"]
        if (oracle["hot-signal-mode"] != mode or not proof["marker"] or
                proof["pid"] != oracle["values"]["pid"]):
            return False
        if mode != "two-gear":
            return proof["heavy"] is None
        m = re.search(r"heavy_0x([0-9a-f]+)\+(\d+)$", proof["heavy"] or "")
        site = oracle["values"]["symbol:b4_hot_begin"]
        return bool(m and int(m[1], 16) <= site < int(m[1], 16)+int(m[2]))
    except (TypeError, KeyError, ValueError):
        return False


def litmus_layout(oracle):
    """Independently read the owned ELF symbol starts for the scored layouts."""
    values = oracle["values"]
    result = {}
    for batch in (5, 6):
        group = [values[f"symbol:b{batch}_{word}"] for word in ("x", "y", "results", "epoch")]
        if (any(type(address) is not int or address <= 0 or address % 128 for address in group)
                or len(set(group)) != 4):
            raise ValueError(f"B{batch} litmus words are not on separate aligned cache lines")
        result[f"b{batch}"] = group
    return result


def litmus_span(oracle, kernel):
    values = oracle["values"]
    begin, end = values["symbol:" + kernel], values["symbol:" + kernel + "_ops_end"]
    if (type(begin) is not int or type(end) is not int or begin <= 0 or begin % 4 or
            end % 4 or not 4 <= end - begin <= 64):
        raise ValueError(f"Invalid memory kernel ELF span: {kernel}")
    return begin, end


def heavy_kernel_line(line, begin, end):
    """A single actual installed-heavy region must cover the whole access pair."""
    m = re.search(r"heavy_0x([0-9a-f]+)\+(\d+)$", line or "")
    return bool(m and int(m[1], 16) <= begin and int(m[1], 16)+int(m[2]) >= end)


def release_litmus_score(proc, work, oracle, profile_started):
    mode = oracle["litmus-warm-mode"]
    kernels = oracle["litmus-kernels"]
    try:
        layout = litmus_layout(oracle)
        spans = {kernel: litmus_span(oracle, kernel) for kernel in kernels}
    except (KeyError, TypeError, ValueError) as error:
        raise RuntimeError(f"Missing owned litmus ELF evidence: {error}") from error
    ready = work / "b6-warm-ready"
    until = time.monotonic() + 90
    while not ready.is_file():
        if proc.poll() is not None or time.monotonic() >= until:
            raise RuntimeError("Owned litmus workers did not finish warmup")
        time.sleep(0.01)
    installed = {}
    if mode == "two-gear":
        path = Path(f"/data/local/tmp/perf-{proc.pid}.map")
        until = time.monotonic() + 30
        while time.monotonic() < until and proc.poll() is None:
            try:
                info = path.lstat()
            except FileNotFoundError:
                info = None
            if (info is not None and stat.S_ISREG(info.st_mode) and info.st_uid == os.getuid()
                    and info.st_mtime_ns >= profile_started):
                # Same private, freshly generated owned profiling report
                # convention as the existing ordinary signal fixture.
                path.chmod(0o600)
                lines = path.read_text(errors="replace").splitlines()
                for kernel, (begin, end) in spans.items():
                    line = next((line for line in lines if heavy_kernel_line(line, begin, end)), None)
                    if line is not None:
                        installed[kernel] = line
            if installed.keys() == spans.keys():
                break
            time.sleep(0.05)
        if installed.keys() != spans.keys():
            raise RuntimeError(f"Missing installed heavy access-kernel proof: {sorted(spans.keys()-installed.keys())}")
    if proc.poll() is not None:
        raise RuntimeError("Owned litmus child exited before score release")
    temporary = work / "b6-score-go.tmp"
    temporary.write_bytes(b"K")
    temporary.replace(work / "b6-score-go")
    oracle["litmus-warm-proof"] = {
        "pid": proc.pid, "warm_marker": True, "score_released": True,
        "layout": layout, "installed": installed,
    }


def has_litmus_warm_proof(oracle, mode, kernels):
    if not oracle:
        return False
    try:
        proof = oracle["litmus-warm-proof"]
        if (oracle["litmus-warm-mode"] != mode or oracle["litmus-kernels"] != kernels or
                proof["pid"] != oracle["values"]["pid"] or proof["warm_marker"] is not True or
                proof["score_released"] is not True or proof["layout"] != litmus_layout(oracle)):
            return False
        spans = {k: litmus_span(oracle, k) for k in kernels}
        installed = proof["installed"]
        if not isinstance(installed, dict):
            return False
        if mode != "two-gear":
            return not installed
        return (set(installed) == set(kernels) and
                all(heavy_kernel_line(installed[k], *spans[k]) for k in kernels))
    except (TypeError, KeyError, ValueError):
        return False


def release_code_rewrite(proc, work, oracle, profile_started):
    """Only the tiny owned return function's real pre-rewrite span is scored."""
    mode = oracle["code-rewrite-mode"]
    marker = work / "b7-code-ready"
    deadline = time.monotonic() + 90
    while not marker.is_file():
        if proc.poll() is not None or time.monotonic() >= deadline:
            raise RuntimeError("Owned arithmetic function did not finish warmup")
        time.sleep(0.01)
    raw = marker.read_bytes()
    if len(raw) != 16:
        raise RuntimeError("Invalid owned return function marker")
    address, length = struct.unpack("<QQ", raw)
    page = oracle["values"]["page-size"]
    if length != 8 or address <= 0 or address % page:
        raise RuntimeError("Invalid ordinary return function span")
    installed = None
    if mode == "two-gear":
        path = Path(f"/data/local/tmp/perf-{proc.pid}.map")
        deadline = time.monotonic() + 30
        while proc.poll() is None and time.monotonic() < deadline:
            try:
                info = path.lstat()
            except FileNotFoundError:
                info = None
            if (info is not None and stat.S_ISREG(info.st_mode) and info.st_uid == os.getuid()
                    and info.st_mtime_ns >= profile_started):
                path.chmod(0o600)
                lines = path.read_text(errors="replace").splitlines()
                installed = next((line for line in lines
                                  if heavy_kernel_line(line, address, address + length)), None)
                if installed is not None:
                    break
            time.sleep(0.05)
        if installed is None:
            raise RuntimeError("Missing installed heavy proof for the complete owned return function")
    if proc.poll() is not None:
        raise RuntimeError("Owned return-function probe exited before gate")
    temporary = work / "b7-code-go.tmp"
    temporary.write_bytes(b"K")
    temporary.replace(work / "b7-code-go")
    oracle["values"]["b7-code-address"] = address
    oracle["code-rewrite-proof"] = {"pid": proc.pid, "address": address, "length": length,
                                    "warm_marker": True, "rewrite_released": True,
                                    "installed": installed}


def has_code_rewrite_proof(oracle, mode):
    try:
        values, proof = oracle["values"], oracle["code-rewrite-proof"]
        address = values["b7-code-address"]
        if (oracle["code-rewrite-mode"] != mode or type(address) is not int or
                address <= 0 or address % values["page-size"] or
                proof["address"] != address or proof["length"] != 8 or
                proof["pid"] != values["pid"] or proof["warm_marker"] is not True or
                proof["rewrite_released"] is not True):
            return False
        return (heavy_kernel_line(proof["installed"], address, address+8) if mode == "two-gear"
                else proof["installed"] is None)
    except (TypeError, KeyError, ValueError):
        return False


def ensure_profile_directory():
    """The runtime writes its map to a fixed directory. The workflow makes it
    for two-gear only; the lite tier's own proof needs it as well."""
    path = Path("/data/local/tmp")
    if path.is_dir() and os.access(path, os.W_OK | os.X_OK):
        return
    if os.environ.get("GITHUB_ACTIONS") != "true":
        raise RuntimeError(f"The installed-code proof needs a private writable {path}")
    try:
        subprocess.run(["sudo", "-n", "install", "-d", "-o", str(os.getuid()), "-g", str(os.getgid()),
                        "-m", "0700", str(path)], check=True, timeout=30)
    except subprocess.SubprocessError as error:
        raise RuntimeError(f"Cannot create {path} on the hosted runner: {error}") from error


def installed_line(line, tier, begin, end):
    """One installed region of exactly this tier covers the whole span."""
    m = re.search(rf"(?:^|[\s_]){tier}(?:_range)?_0x([0-9a-f]+)\+(\d+)$", line or "")
    return bool(m and int(m[1], 16) <= begin and int(m[1], 16) + int(m[2]) >= end)


def release_smc_gates(proc, work, oracle, profile_started):
    """Release each rewrite only with its hot code provably installed.

    The map is append-only: a span proven at the second gate has to come from a
    line written after the first gate was released, so from a new translation.
    """
    tier = SMC_TIERS[oracle["smc-mode"]]
    path = Path(f"/data/local/tmp/perf-{proc.pid}.map")

    def lines():
        try:
            info = path.lstat()
        except FileNotFoundError:
            return []
        if not (stat.S_ISREG(info.st_mode) and info.st_uid == os.getuid()
                and info.st_mtime_ns >= profile_started):
            return []
        path.chmod(0o600)
        return path.read_text(errors="replace").splitlines()

    gates, released = [], 0
    oracle["smc-proof"] = {"pid": proc.pid, "gates": gates}
    for number, length in enumerate(oracle["smc-gates"], 1):
        marker = work / f"smc-ready-{number}"
        deadline = time.monotonic() + 90
        while not marker.is_file():
            if proc.poll() is not None or time.monotonic() >= deadline:
                raise RuntimeError(f"Own generated code did not reach gate {number}")
            time.sleep(0.01)
        raw = marker.read_bytes()
        if len(raw) != 16:
            raise RuntimeError("Invalid generated-code marker")
        address, actual = struct.unpack("<QQ", raw)
        if actual != length or address <= 0 or address % 4:
            raise RuntimeError("Invalid generated-code span")
        installed = index = None
        if tier is not None:
            current = []
            deadline = time.monotonic() + 30
            while proc.poll() is None and time.monotonic() < deadline:
                current = lines()
                index = next((i for i in range(released, len(current))
                              if installed_line(current[i], tier, address, address + length)), None)
                if index is not None:
                    installed = current[index]
                    break
                time.sleep(0.05)
            if installed is None:
                raise RuntimeError(f"Missing installed {tier} proof for the generated code at gate {number}")
            # The guest only sleeps now. Let queued translations of the old
            # code arrive, so that they do not count for the next gate.
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline:
                time.sleep(0.2)
                before, current = len(current), lines()
                if len(current) == before:
                    break
            released = len(current)
        if proc.poll() is not None:
            raise RuntimeError(f"Generated-code probe exited before gate {number}")
        gates.append({"address": address, "length": length, "installed": installed,
                      "index": index, "released": released})
        oracle["values"][f"smc-gate-{number}-address"] = address
        temporary = work / f"smc-go-{number}.tmp"
        temporary.write_bytes(b"K")
        temporary.replace(work / f"smc-go-{number}")


def has_smc_proof(oracle, mode, requirement):
    try:
        values, proof = oracle["values"], oracle["smc-proof"]
        tier = SMC_TIERS[mode]
        if (oracle["smc-mode"] != mode or proof["pid"] != values["pid"] or
                [gate["length"] for gate in proof["gates"]] != requirement["gates"]):
            return False
        if (requirement.get("distinct_addresses") and
                len({gate["address"] for gate in proof["gates"]}) != len(proof["gates"])):
            return False
        released = 0
        for number, gate in enumerate(proof["gates"], 1):
            address = gate["address"]
            if (type(address) is not int or address <= 0 or address % 4 or
                    values[f"smc-gate-{number}-address"] != address):
                return False
            if tier is None:
                if gate["installed"] is not None or gate["index"] is not None:
                    return False
                continue
            if (not installed_line(gate["installed"], tier, address, address + gate["length"]) or
                    not released <= gate["index"] < gate["released"]):
                return False
            released = gate["released"]
        return True
    except (TypeError, KeyError, ValueError):
        return False


def ordinary_run(cmd, cwd, out, err, timeout, oracle):
    before = time.monotonic_ns()
    hot_profile = oracle.get("hot-signal-mode") == "two-gear"
    litmus_profile = oracle.get("litmus-warm-mode") == "two-gear"
    smc_tier = SMC_TIERS[oracle["smc-mode"]] if "smc-mode" in oracle else None
    if smc_tier is not None:
        ensure_profile_directory()
    profile = (hot_profile or litmus_profile or oracle.get("code-rewrite-mode") == "two-gear"
               or smc_tier is not None)
    profile_started = time.time_ns()
    b8_clock_bound(oracle, "before")
    if oracle.get("last-clocks"):
        d13_module("last_fixture").clock_bounds(oracle, "before")
    if oracle.get("d13-tai"):
        oracle["values"]["d13-tai-before"] = time.clock_gettime_ns(11) // 10**9
    extra = dict(oracle.get("s2-env", {}))
    if profile:
        extra["BERBERIS_PROFILING"] = "1"
    env = dict(os.environ, **extra) if extra else None
    pinned = oracle["values"].get("pinned-cpu")
    original_affinity = os.sched_getaffinity(0) if pinned is not None else None
    stack_bytes = oracle.get("s2-stack-bytes")
    original_stack = resource.getrlimit(resource.RLIMIT_STACK) if stack_bytes is not None else None
    try:
        if stack_bytes is not None:
            resource.setrlimit(resource.RLIMIT_STACK, (stack_bytes, original_stack[1]))
        if pinned is not None:
            os.sched_setaffinity(0, {pinned})
            if os.sched_getaffinity(0) != {pinned}:
                raise RuntimeError("getcpu fixture failed to bind to one nonzero CPU")
        proc = subprocess.Popen(cmd, stdout=out, stderr=err, cwd=cwd,
                                start_new_session=True, env=env)
    finally:
        if original_affinity is not None:
            os.sched_setaffinity(0, original_affinity)
        if original_stack is not None:
            resource.setrlimit(resource.RLIMIT_STACK, original_stack)
    oracle["values"].update({"pid": proc.pid, "monotonic-before-ns": before,
                             "monotonic-before-sec": before // 10**9,
                             "realtime-before-ns": profile_started})
    try:
        if oracle.get("d13-wait"):
            d13_module("d13_wait").deliver(proc, cwd, oracle)
        if oracle.get("host-pid-fixture"):
            temporary = cwd / "host-pid.tmp"
            temporary.write_bytes(struct.pack("<q", proc.pid))
            temporary.replace(cwd / "host-pid")
        if oracle.get("blocked-read-interrupt"):
            deliver_blocked_read_signal(proc, cwd, oracle)
        if oracle.get("hot-signal-mode"):
            deliver_hot_signal(proc, cwd, oracle, profile_started)
        if oracle.get("litmus-warm-mode"):
            release_litmus_score(proc, cwd, oracle, profile_started)
        if oracle.get("code-rewrite-mode"):
            release_code_rewrite(proc, cwd, oracle, profile_started)
        if "smc-mode" in oracle:
            release_smc_gates(proc, cwd, oracle, profile_started)
        return proc.wait(timeout=timeout), None, None
    except subprocess.TimeoutExpired:
        state = snapshot_timeout(proc, err)
        kill_own_group(proc)
        proc.wait()
        state["harness_kill_exit"] = proc.returncode
        return None, f"timeout after {timeout}s", state
    finally:
        # Child processes in this freshly created session cannot leak to the next
        # named case even if its parent exits without reaping them.
        kill_own_group(proc)
        proc.wait()
        if profile:
            path = Path(f"/data/local/tmp/perf-{proc.pid}.map")
            try:
                info = path.lstat()
            except FileNotFoundError:
                info = None
            if (info is not None and stat.S_ISREG(info.st_mode) and info.st_uid == os.getuid()
                    and info.st_mtime_ns >= profile_started):
                path.unlink()
        after = time.monotonic_ns()
        oracle["values"].update({"monotonic-after-ns": after,
                                 "monotonic-after-sec": after // 10**9,
                                 "realtime-after-ns": time.time_ns()})
        b8_clock_bound(oracle, "after")
        if oracle.get("last-clocks"):
            d13_module("last_fixture").clock_bounds(oracle, "after")
        if oracle.get("d13-tai"):
            oracle["values"]["d13-tai-after"] = time.clock_gettime_ns(11) // 10**9

def heavy_run(cmd, cwd, out, err, site, timeout):
    env = dict(os.environ, BERBERIS_PROFILING="1")
    started = time.time_ns()
    proc = subprocess.Popen([*cmd, "warm"], cwd=cwd, stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE, stderr=err, env=env, start_new_session=True)
    map_path = Path(f"/data/local/tmp/perf-{proc.pid}.map")
    proof = None
    execution_error = None
    timeout_receipt = None
    try:
        if not select.select([proc.stdout], [], [], 90)[0] or proc.stdout.read(1) != b"W":
            raise RuntimeError("syscall warmup failed or timed out")
        until = time.monotonic() + 10
        while time.monotonic() < until:
            if map_path.is_file() and map_path.stat().st_mtime_ns >= started:
                map_path.chmod(0o600)
                for line in map_path.read_text(errors="replace").splitlines():
                    m = re.search(r"heavy_0x([0-9a-f]+)\+(\d+)$", line)
                    if m and int(m[1], 16) <= site < int(m[1], 16) + int(m[2]):
                        proof = line
                        break
            if proof: break
            time.sleep(0.1)
        if not proof:
            raise RuntimeError(f"No installed heavy region covering SVC 0x{site:x}")
        try:
            stdout, _ = proc.communicate(input=b"K", timeout=timeout)
            out.write(stdout)
        except subprocess.TimeoutExpired as e:
            timeout_receipt = snapshot_timeout(proc, err)
            kill_own_group(proc)
            stdout, _ = proc.communicate()
            out.write(stdout if stdout is not None else (e.output or b""))
            execution_error = f"timeout after {timeout}s following heavy proof"
    except (OSError, RuntimeError) as error:
        execution_error = str(error)
        if proc.poll() is None:
            timeout_receipt = snapshot_timeout(proc, err)
            kill_own_group(proc)
        stdout, _ = proc.communicate()
        out.write(stdout)
    finally:
        if proc.poll() is None:
            kill_own_group(proc)
            proc.wait()
        if map_path.is_file() and map_path.stat().st_mtime_ns >= started:
            map_path.unlink()
    return proc.returncode, execution_error, proof, timeout_receipt


def queue_limit(group):
    return 3 if group in REQUEUE_GROUPS else 1


def queue_rows(group, attempt):
    rows = attempt["records"]
    if not isinstance(rows, list) or any(
            not isinstance(row, list) or len(row) != 5 or
            any(type(value) is not int for value in row) for row in rows):
        raise ValueError("invalid queue attempt raw records")
    values = {(group, *row[:4]): row[4] for row in rows}
    if len(values) != len(rows):
        raise ValueError("duplicate queue attempt raw records")
    return values


def kind7_operation_valid(group, values):
    """Retry only an observed zero before the worker's own entry marker.

    The raw slots distinguish uncalled from actual zero and preserve every
    attempt. WAKE_OP changes the second word even on zero; never replay it.
    """
    count = values[(group, 98, 56, 0, 0)]
    if type(count) is not int or not 1 <= count <= 3:
        return False
    if group == "futex-wake-op-queued" and count != 1:
        return False
    returns = [values[(group, 98, 57 + i, 0, 0)] for i in range(3)]
    before_wait = [values[(group, 98, 60 + i, 0, 0)] for i in range(3)]
    return (returns == [0] * (count - 1) + [1] + [-1000] * (3 - count)
            and before_wait == [1] * (count - 1) + [0] + [-1000] * (3 - count)
            and values[(group, 98, 46, 0, 0)] == returns[count - 1])



def queue_attempt_status(group, g, records, attempt):
    """Only the exact reviewed requeue transition may start another probe."""
    try:
        values = queue_rows(group, attempt)
        if (attempt["returncode"] != exit_value(g) or
                attempt["execution_error"] is not None or attempt["parse_errors"] != [] or
                type(attempt["pid"]) is not int or attempt["pid"] <= 0 or
                set(values) != set(g["rows"])):
            return "invalid"
        # Every in-process operation attempt must be accounted for. A final
        # zero, an unproven pre-call zero, repeated WAKE_OP, timeout, missing
        # worker or other failure cannot turn into a fresh probe retry.
        if not kind7_operation_valid(group, values):
            return "invalid"
        triplet = tuple(values[(group, 98, case, 0, 0)] for case in (46, 47, 48))
        retry = group in REQUEUE_GROUPS and triplet == (1, 1, 0)
        if group in REQUEUE_GROUPS and not retry and triplet != (1, 0, 1):
            return "invalid"
        for key in g["rows"]:
            wanted = resolve_expected(records[key]["expected"], None, None, "actual",
                                      values, group)
            if retry and key in ((group, 98, 47, 0, 0), (group, 98, 48, 0, 0)):
                continue
            if not matches(values[key], wanted):
                return "invalid"
        return "retry" if retry else "clean"
    except (KeyError, TypeError, ValueError):
        return "invalid"


def queue_history_errors(group, g, records, history, count, selected, rc, pid):
    """Validate all prior attempts and the unmodified final selected receipt."""
    if (not isinstance(history, list) or type(count) is not int or
            count != len(history) or not 1 <= count <= queue_limit(group)):
        return ["missing or invalid bounded queue attempt count"]
    if any(not isinstance(attempt, dict) or type(attempt.get("attempt")) is not int or
           attempt["attempt"] != number for number, attempt in enumerate(history, 1)):
        return ["invalid queue attempt numbering"]
    statuses = [queue_attempt_status(group, g, records, attempt) for attempt in history]
    errors = []
    if any(status != "retry" for status in statuses[:-1]):
        errors.append("retried a queue attempt other than the exact permitted requeue transition")
    if statuses[-1] != "clean":
        errors.append("no clean final queue attempt")
    try:
        final = history[-1]
        if (queue_rows(group, final) != selected or
                final["returncode"] != rc or final["pid"] != pid):
            errors.append("final queue attempt differs from scored receipt")
    except (KeyError, TypeError, ValueError):
        errors.append("invalid final queue attempt")
    return errors


def run_queue_attempts(args, group, g, records, cmd, work, entry):
    # A complete fresh probe starts a new worker and own words every time.
    # No retries for WAKE_OP or unrelated failures. Retain every raw file and
    # every observed value even when an allowed transient precedes a pass.
    history = []
    entry["queue_attempts"] = history
    for attempt in range(1, queue_limit(group) + 1):
        output = args.output / f"{group}-attempt-{attempt}.bin"
        diagnostic = args.output / f"{group}-attempt-{attempt}.err"
        with output.open("wb") as out, diagnostic.open("wb") as err:
            rc, error, state = ordinary_run(cmd, work, out, err, args.timeout, entry["oracle"])
        entry.update(returncode=rc, execution_error=error, timeout_state=state)
        raw, parse_errors = transcript(output)
        receipt = {"attempt": attempt, "pid": entry["oracle"]["values"].get("pid"),
                   "returncode": rc, "execution_error": error, "parse_errors": parse_errors,
                   "records": [[*key, value] for key, value in sorted(raw.items())]}
        history.append(receipt)
        entry["queue_attempt_count"] = len(history)
        # Keep the scored transcript exactly equal to the last actual run.
        (args.output / f"{group}.bin").write_bytes(output.read_bytes())
        (args.output / f"{group}.err").write_bytes(diagnostic.read_bytes())
        status = queue_attempt_status(group, g, records, receipt)
        print(f"{args.mode} {group}: attempt {attempt}/{queue_limit(group)} "
              f"{status}; {json.dumps(receipt, sort_keys=True)}", flush=True)
        if status != "retry":
            break
    # Do not synthesize a passing exit or observations if all three had the
    # allowed transient. collect/compare/summary all require a clean last probe.

def run_groups(args):
    records, _, _, groups, _, heavy_groups = expected_spec(args.spec, args.inventory)
    groups = select_groups(groups, args.category)
    args.output.mkdir(parents=True, exist_ok=False)
    prefix = []
    if args.mode != "native":
        if not args.runner or not args.root:
            raise ValueError("Translated execution needs --runner and --root")
        prefix = ["bash", str(args.runner.resolve()), args.mode, str(args.root.resolve())]
    core_pattern = Path("/proc/sys/kernel/core_pattern").read_text().strip()
    if args.diagnose_core:
        # One controlled baseline on the disposable hosted VM, never on a local
        # computer and never write a large direct core file. The normal gated
        # runs below will be repeated with a non-piped pattern and limit zero.
        if os.environ.get("GITHUB_ACTIONS") != "true" or args.mode != "interpret-only":
            raise ValueError("Core-handler diagnostic is hosted CI interpret-only")
        if not core_pattern.startswith("|"):
            print("Original core_pattern is not piped; skip original-handler run to avoid a direct core file")
            write_json(args.output / "core-diagnostic-skipped.json", {"core_pattern": core_pattern})
            return
        names = {"epoll_ctl-2", "fstat-2", "newfstatat-2", "openat-2"}
        if not names <= groups.keys(): raise ValueError("Missing diagnostic bad-pointer groups")
        groups = {name: group for name, group in groups.items() if name in names}
    else:
        # Every child inherits the no-core limit; CI sets a non-piped pattern,
        # because a piped kernel handler can ignore RLIMIT_CORE.
        resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
        if args.mode != "native" and core_pattern.startswith("|"):
            raise ValueError("A piped core handler can obscure bad-pointer process exit; disable it on the CI runner")
    print(f"{args.mode} core_pattern={core_pattern!r}; RLIMIT_CORE={resource.getrlimit(resource.RLIMIT_CORE)}")
    kernel = subprocess.check_output(["uname", "-r"], text=True).strip()
    print(f"{args.mode} uname -r: {kernel}")
    index = {}
    litmus_kernels = {k for g in groups.values() for k in g["litmus_kernels"]}
    site, elf_values = probe_symbols(args.probe, litmus_kernels)
    if args.simulate_failure_group and args.simulate_failure_group not in groups:
        raise ValueError("Invalid negative-control group")
    for group, g in sorted(groups.items()):
        argument = "not-a-number" if group == args.simulate_failure_group else g["argument"]
        program = args.probe
        if group.startswith("s2-"):
            program = d13_module("s2_fixture").program(group, args.probe)
        cmd = prefix + [str(program.resolve()), argument]
        entry = {"argument": g["argument"], "returncode": None, "execution_error": None,
                 "oracle": None, "heavy": None, "kernel": kernel, "svc_site": site,
                 "core_pattern": core_pattern, "timeout_state": None}
        with tempfile.TemporaryDirectory(prefix="syscall-", dir=args.cwd.resolve()) as tmp:
            work = Path(tmp)
            lock = None
            try:
                entry["oracle"], lock = prepare_case(work, group, args.mode, args.probe)
                if group in ("process-exec-arm", "process-exec-empty", "process-exec-denied"):
                    target = work / "b6-arm-target"
                    target.write_bytes(args.probe.read_bytes())
                    target.chmod(0o600 if group == "process-exec-denied" else 0o700)
                elif group == "process-exec-invalid":
                    target = work / "b6-invalid-elf"
                    target.write_bytes(b"ordinary non-executable text\n")
                    target.chmod(0o700)
                entry["oracle"]["values"].update(elf_values)
                if g["litmus_kernels"]:
                    entry["oracle"].update({"litmus-warm-mode": args.mode,
                                            "litmus-kernels": g["litmus_kernels"]})
                if g["smc"]:
                    entry["oracle"].update({"smc-mode": args.mode, "smc-gates": g["smc"]["gates"]})
                score_timeout = (max(args.timeout, 120)
                                 if group in ("litmus-sb-dmb-warmed", "litmus-sb-ldar-stlr-warmed", "b8-signal-computation")
                                 else g.get("timeout", args.timeout))
                if group in QUEUE_GROUPS:
                    run_queue_attempts(args, group, g, records, cmd, work, entry)
                else:
                    with (args.output / f"{group}.bin").open("wb") as out, \
                         (args.output / f"{group}.err").open("wb") as err:
                        if args.mode == "two-gear" and group in heavy_groups:
                            rc, error, proof, state = heavy_run(cmd, work, out, err, site, args.timeout)
                            entry.update(returncode=rc, execution_error=error, heavy=proof, timeout_state=state)
                        else:
                            rc, error, state = ordinary_run(cmd, work, out, err, score_timeout, entry["oracle"])
                            entry.update(returncode=rc, execution_error=error, timeout_state=state)
                if group == "allowed-cpu":
                    pin = second_cpu(entry["oracle"])
                    if pin is None:
                        entry["secondary_cpu"] = {"status": "unavailable"}
                        print(f"{args.mode} allowed-cpu: one distinct nonzero CPU sample only; "
                              f"affinity={entry['oracle']['sets']['allowed-cpus']}", flush=True)
                    else:
                        oracle = {"values": dict(entry["oracle"]["values"])}
                        oracle["values"]["pinned-cpu"] = pin
                        with (args.output / "allowed-cpu-secondary.bin").open("wb") as out, \
                             (args.output / "allowed-cpu-secondary.err").open("wb") as err:
                            rc, error, state = ordinary_run(cmd, work, out, err, args.timeout, oracle)
                        entry["secondary_cpu"] = {"status": "run", "pinned": pin,
                            "returncode": rc, "execution_error": error, "timeout_state": state}
                        print(f"{args.mode} allowed-cpu secondary pin={pin}, exit={rc}, error={error}")
                entry["s2"] = case_receipt(work, group)
                if entry["s2"]: print(f"{args.mode} {group}: {json.dumps(entry['s2'])}", flush=True)
            except (OSError, ValueError, RuntimeError) as error:
                entry["execution_error"] = str(error)
            finally:
                if lock is not None: os.close(lock)
        index[group] = entry
        if args.mode == "native" and group.startswith(CONTROLLED):
            try:
                entry["d13_negative"] = d13_module().run_control(
                    args, group, cmd,
                    lambda work, name, mode: prepare_case(work, name, mode, args.probe),
                    ordinary_run, case_receipt)
            except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as exc:
                entry["d13_negative"] = {"error": str(exc)}
        print(f"{args.mode} {group}: exit={entry['returncode']} error={entry['execution_error']} "
              f"heavy={entry['heavy']}; argument={argument}; {shlex.join(cmd)}", flush=True)
        write_json(args.output / "index.json", index)


def transcript(path):
    data = path.read_bytes()
    vals, errors = {}, []
    size = struct.calcsize("<IIqII")
    if len(data) % size: errors.append("truncated record")
    for nr, case, val, thread, rnd in struct.iter_unpack("<IIqII", data[:len(data)//size*size]):
        key = nr, case, thread, rnd
        if key in vals: errors.append(f"duplicate record {key}")
        else: vals[key] = val
    return vals, errors

def guest_fault(path, entry, group):
    """Only a fully attested, single-observation SVC fault can identify a known hang.

    A generic command timeout, missing stderr, fault at another instruction or
    another syscall never qualifies. The first hosting run reports SIGSEGV at
    the attempted SVC with X8 set to the expected guest syscall, then no return.
    """
    timeout = re.fullmatch(r"timeout after (\d+)s", str(entry.get("execution_error")))
    rc = entry.get("returncode")
    if len(group["rows"]) != 1 or (not timeout and (not isinstance(rc, int) or rc >= 0)):
        return None
    if timeout and (rc is not None or not entry.get("timeout_state")):
        return None
    if not timeout and entry.get("execution_error"):
        return None
    try:
        stderr = path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return None
    faults = re.findall(r"Guest signal (\d+) \(fault_addr=(0x[0-9a-f]+), pc=(0x[0-9a-f]+)\) has no guest handler", stderr)
    syscall_regs = re.findall(r"\bx8 =([0-9a-f]+)\b", stderr)
    if len(faults) != 1 or len(syscall_regs) != 1:
        return None
    signum, address, pc = faults[0]
    nr = int(syscall_regs[0], 16)
    if nr != group["rows"][0][1] or int(pc, 16) != entry.get("svc_site"):
        return None
    if not timeout and rc != -int(signum):
        return None
    ending = f"timeout:{timeout[1]}s" if timeout else f"exit:{rc}"
    return {"observed": f"guest-signal:{signum}@{address}/{ending}",
            "guest_pc": pc, "svc_site": entry["svc_site"], "syscall_nr": nr}


def stage_timeout(path, entry, group):
    """Exactly where a case with its own short deadline stopped.

    Such a case writes its records in one fixed order. Only the case's declared
    deadline, a process that was still alive, and complete records that are an
    exact beginning of that order identify the stop; anything else stays an
    ordinary failure. The last completed record names the place. The same goes for
    a case in STAGED that a signal ended.
    """
    limit, rc = group.get("timeout"), entry.get("returncode")
    if type(limit) is not int:
        return None
    if (rc is None and entry.get("timeout_state") and
            entry.get("execution_error") == f"timeout after {limit}s"):
        ending = f"stalled:{limit}s"
    elif (group["argument"] in STAGED and type(rc) is int and rc < 0 and
            not entry.get("execution_error")):
        ending = f"crashed:{-rc}"
    else:
        return None
    try:
        data = path.read_bytes()
    except OSError:
        return None
    if not data or len(data) % struct.calcsize("<IIqII"):
        return None
    done = [(nr, case, thread, rnd) for nr, case, _, thread, rnd in struct.iter_unpack("<IIqII", data)]
    scheduled = [key[1:] for key in group["rows"]]
    if done != scheduled[:len(done)]:
        return None
    return {"observed": ending + "@" + ".".join(map(str, done[-1])),
            "completed": len(done), "scheduled": len(scheduled)}


def saved_x0_class(receipt, oracle):
    """Classify the single ordinary self-signal's raw register observation."""
    pid, raw = receipt["getpid"], receipt["raw_x0"]
    if (type(pid) is not int or pid <= 0 or
            pid != oracle["values"]["pid"] or type(raw) is not int):
        raise ValueError("saved-x0 receipt lacks verified own getpid or raw register")
    return 0 if raw == 0 else 1 if raw == pid else 2


def reset_action_class(receipt, oracle):
    """Ordinary one-shot disposition: default, the exact owned handler, other."""
    raw = receipt["raw_handler"]
    handler = oracle["values"]["symbol:b7_wait_handler"]
    if type(raw) is not int or type(handler) is not int or handler <= 0:
        raise ValueError("missing independently identified owned handler")
    return 0 if raw == 0 else 1 if raw == handler else 2


def symlink_atime_class(receipt, oracle):
    """Compare the complete sec/nsec pair with the prepared stat and host clock."""
    stat = oracle["stat"]["b7-target"]
    values = oracle["values"]
    sec, ns = receipt["sec"], receipt["nsec"]
    wanted_sec, wanted_ns = stat["atime_sec"], stat["atime_nsec"]
    before, after = values["realtime-before-ns"], values["realtime-after-ns"]
    if (any(type(v) is not int for v in (sec, ns, wanted_sec, wanted_ns, before, after))
            or not 0 <= wanted_ns < 10**9 or not 0 < before <= after):
        raise ValueError("invalid independent symlink access-time oracle")
    if not 0 <= ns < 10**9:
        return 2
    if (sec, ns) == (wanted_sec, wanted_ns):
        return 0
    return 1 if before <= sec * 10**9 + ns <= after else 2



def collect(directory, groups):
    index = read_json(directory / "index.json") if (directory / "index.json").exists() else {}
    result = {}
    for name, g in groups.items():
        entry = index.get(name, {})
        errors = []
        if entry.get("argument") != g["argument"]: errors.append("missing or invalid execution record")
        if entry.get("execution_error"): errors.append(str(entry["execution_error"]))
        try:
            raw, bad = transcript(directory / f"{name}.bin")
            vals = {(name, *key): val for key, val in raw.items()}
            errors += bad
        except (OSError, ValueError) as e:
            vals = {}; errors.append(f"missing/invalid transcript: {e}")
        if vals.keys() - set(g["rows"]): errors.append(f"unexpected records {sorted(vals.keys()-set(g['rows']))}")
        if name in QUEUE_GROUPS:
            # Compare the recorded history with the actual retained binary files,
            # not a selected or rewritten subset of their observed words.
            try:
                history = entry["queue_attempts"]
                if not isinstance(history, list) or not 1 <= len(history) <= queue_limit(name):
                    raise ValueError("invalid queue attempt history")
                expected_files = {f"{name}-attempt-{number}.{suffix}"
                                  for number in range(1, len(history) + 1)
                                  for suffix in ("bin", "err")}
                observed_files = {path.name for path in directory.glob(f"{name}-attempt-*")}
                if observed_files != expected_files:
                    raise ValueError("queue attempt file count differs from receipt")
                for number, attempt in enumerate(history, 1):
                    raw, parse_errors = transcript(directory / f"{name}-attempt-{number}.bin")
                    if (attempt["attempt"] != number or
                            queue_rows(name, attempt) != {(name, *key): v for key, v in raw.items()} or
                            attempt["parse_errors"] != parse_errors):
                        raise ValueError(f"queue attempt {number} differs from raw records")
            except (OSError, KeyError, TypeError, ValueError) as error:
                errors.append(f"invalid queue attempt evidence: {error}")
        saved_x0 = None
        if name == "signal-registers-all":
            # Keep the actual unmodified register and getpid return in the
            # binary transcript and group receipt. Only the exact class is
            # admitted to the value comparator and known-error registry.
            key = (name, 139, 100, 0, 0)
            saved_x0 = {"raw_x0": vals.get(key),
                        "getpid": vals.get((name, 172, 100, 0, 0))}
            try:
                vals[key] = saved_x0_class(saved_x0, entry.get("oracle"))
            except (KeyError, TypeError, ValueError) as error:
                errors.append(f"invalid saved-x0 receipt: {error}")
        reset_action = None
        symlink_atime = None
        if name == "signal-self-resethand":
            key = (name, 134, 8, 0, 0)
            reset_action = {"raw_handler": vals.get(key)}
            try:
                vals[key] = reset_action_class(reset_action, entry.get("oracle"))
            except (KeyError, TypeError, ValueError) as error:
                errors.append(f"invalid reset disposition receipt: {error}")
        if name == "file-stat-symlink":
            sec_key, ns_key = (name, 80, 30, 0, 0), (name, 80, 31, 0, 0)
            symlink_atime = {"sec": vals.get(sec_key), "nsec": vals.get(ns_key)}
            try:
                classified = symlink_atime_class(symlink_atime, entry.get("oracle"))
                vals[sec_key] = vals[ns_key] = classified
            except (KeyError, TypeError, ValueError) as error:
                errors.append(f"invalid symlink access-time receipt: {error}")

        result[name] = {"entry": entry, "values": vals, "errors": errors,
                        "saved_x0": saved_x0, "reset_action": reset_action,
                        "symlink_atime": symlink_atime,
                        "stall": stage_timeout(directory / f"{name}.bin", entry, g),
                        "fault": guest_fault(directory / f"{name}.err", entry, g)}
    return result, sorted(set(index) - groups.keys())


def resolve_expected(value, native_oracle, actual_oracle, side, observations, group):
    if isinstance(value, int): return value
    oracle = native_oracle if side == "native" else actual_oracle
    def resolve(x):
        return resolve_expected(x, native_oracle, actual_oracle, side, observations, group)
    if set(value) == {"native_flag"}: return native_oracle["flags"][value["native_flag"]]
    if set(value) == {"host_stat", "field"}: return oracle["stat"][value["host_stat"]][value["field"]]
    if set(value) == {"host_value"}: return oracle["values"][value["host_value"]]
    if set(value) == {"range"} and len(value["range"]) == 2:
        low, high = map(resolve, value["range"])
        if type(low) is int and type(high) is int and low <= high:
            return {"range": [low, high]}
    if set(value) == {"one_of"}:
        choices = value["one_of"]
        if isinstance(choices, dict):
            choices = oracle["sets"][choices["host_values"]]
        if choices and all(type(x) is int for x in choices):
            return {"one_of": sorted(set(choices))}
    if set(value) == {"iriw_ordered_second_pair"}:
        # The two readers observe x,y and y,x respectively. With explicit
        # DMB or acquire ordering, both observing (1,0) in the same round is
        # forbidden. Keep the two full raw pairs and derive the independent
        # same-round allowed set separately for native and translated runs.
        if group not in ("litmus-iriw-dmb", "litmus-iriw-ldar-stlr",
                         "litmus-iriw-dmb-warmed", "litmus-iriw-ldar-stlr-warmed"):
            raise ValueError("IRIW ordered-pair criterion outside its named cases")
        first = observations[(group, *value["iriw_ordered_second_pair"])]
        pairs = [0, 1, 1 << 32, (1 << 32) | 1]
        if type(first) is not int or first not in pairs:
            raise ValueError(f"Invalid first IRIW reader value {first}")
        if first == 1 << 32:
            pairs.remove(1 << 32)
        return {"one_of": pairs}
    if set(value) == {"relation"}:
        rel = value["relation"]
        if (rel["op"] in ("eq", "ne", "gt", "ge", "lt", "le")
                and len(rel["record"]) == 4):
            other = observations[(group, *rel["record"])]
            if type(other) is int:
                return {"relation": {"op": rel["op"], "other": other}}
    if set(value) == {"all_of"} and value["all_of"]:
        return {"all_of": [resolve(x) for x in value["all_of"]]}
    raise ValueError(f"Unknown independent expected value {value}")


def matches(actual, criterion):
    if type(actual) is not int or criterion is None:
        return False
    if isinstance(criterion, int): return actual == criterion
    if "range" in criterion:
        lo, hi = criterion["range"]
        return lo <= actual <= hi
    if "one_of" in criterion: return actual in criterion["one_of"]
    if "relation" in criterion:
        relation = criterion["relation"]
        other = relation["other"]
        return {"eq": actual == other, "ne": actual != other, "gt": actual > other,
                "ge": actual >= other, "lt": actual < other, "le": actual <= other}[relation["op"]]
    if "all_of" in criterion:
        return all(matches(actual, item) for item in criterion["all_of"])
    return False


def compare(args):
    records, _, _, all_groups, _, heavy_groups = expected_spec(args.spec, args.inventory)
    groups = select_groups(all_groups, args.category)
    selected_labels = {records[key]["label"] for g in groups.values() for key in g["rows"]}
    selected_labels.update("@exit/" + name for name in groups)
    known = {key: val for key, val in known_failures(records, all_groups).items()
             if key[0] in selected_labels} if args.mode != "native" else {}
    native, nextra = collect(args.native, all_groups)
    actual, aextra = collect(args.actual, groups)
    errors = [f"unexpected native groups: {nextra}"] if nextra else []
    if aextra: errors.append(f"unexpected {args.mode} groups: {aextra}")
    matched = set()
    rows, group_reports = [], {}
    mutate_label = args.mutate_label
    if mutate_label and mutate_label not in selected_labels:
        raise ValueError("Negative-control label not in selected category")
    if args.mutate_exit and args.mutate_exit not in groups:
        raise ValueError("Negative-control exit not in selected category")
    for name, g in groups.items():
        n, a = native[name], actual[name]
        ne, ae = n["entry"], a["entry"]
        nrc, arc = ne.get("returncode"), ae.get("returncode")
        if args.mutate_exit == name: arc = (exit_value(g) + 1) & 255
        nerrors, aerrors = list(n["errors"]), list(a["errors"])
        if name.startswith(CONTROLLED):
            nerrors.extend(d13_module().inspect(args.native, name, ne, g, records,
                                                 transcript, resolve_expected, matches))
        if name == "s2-altered-signature":
            signatures = d13_module("s2_fixture")
            nerrors.extend(signatures.signature_errors(ne.get("s2"), native=True))
            aerrors.extend(signatures.signature_errors(ae.get("s2"), native=args.mode == "native"))
            if not signatures.accepts_unaltered((ne.get("d13_negative") or {}).get("s2")):
                nerrors.append("negative control: an unaltered signature was not accepted")
        if name in QUEUE_GROUPS:
            for case, entry, diagnostics in ((n, ne, nerrors), (a, ae, aerrors)):
                diagnostics.extend(queue_history_errors(
                    name, g, records, entry.get("queue_attempts"), entry.get("queue_attempt_count"),
                    case["values"], entry.get("returncode"),
                    (entry.get("oracle") or {}).get("values", {}).get("pid")))
        nsecondary = asecondary = None
        if name == "allowed-cpu":
            nsecondary = secondary_cpu_receipt(ne, args.native) if ne.get("oracle") else {}
            asecondary = secondary_cpu_receipt(ae, args.actual) if ae.get("oracle") else {}
            nerrors.extend(secondary_cpu_errors(ne.get("oracle"), nsecondary))
            aerrors.extend(secondary_cpu_errors(ae.get("oracle"), asecondary))
        if name in ("signal-interrupt", "signal-restart-read"):
            if not has_blocked_read_proof(ne.get("oracle")):
                nerrors.append("no independent native blocked-read signal proof")
            if not has_blocked_read_proof(ae.get("oracle")):
                aerrors.append("no independent translated blocked-read signal proof")
        if name == "memory-code-warmed-rewrite":
            if not has_code_rewrite_proof(ne.get("oracle"), "native"):
                nerrors.append("no independent native warm-before-rewrite proof")
            if not has_code_rewrite_proof(ae.get("oracle"), args.mode):
                aerrors.append("no independent translated warm-before-rewrite proof")
        if g["smc"]:
            if not has_smc_proof(ne.get("oracle"), "native", g["smc"]):
                nerrors.append("no independent native hot-code gate receipt")
            if not has_smc_proof(ae.get("oracle"), args.mode, g["smc"]):
                aerrors.append("no installed-code proof of this mode's own tier before the rewrite")
        if name == "signal-hot":
            if not has_hot_signal_proof(ne.get("oracle"), "native"):
                nerrors.append("no independent native own-hot-loop signal proof")
            if not has_hot_signal_proof(ae.get("oracle"), args.mode):
                aerrors.append("no independent translated own-hot-loop signal proof")
        if g["litmus_kernels"]:
            if not has_litmus_warm_proof(ne.get("oracle"), "native", g["litmus_kernels"]):
                nerrors.append("no independent native warm-before-score proof")
            if not has_litmus_warm_proof(ae.get("oracle"), args.mode, g["litmus_kernels"]):
                aerrors.append("no independent translated warm-before-score kernel proof")
        known_exit = False
        for key in g["rows"]:
            if records[key]["label"] == mutate_label and key in a["values"]:
                a["values"][key] = args.mutate_value
        for key in g["rows"]:
            row = records[key]
            label = row["label"]
            nv, av = n["values"].get(key), a["values"].get(key)
            status = "not run"
            nw = aw = None
            try:
                nw = resolve_expected(row["expected"], ne.get("oracle"), ae.get("oracle"),
                                      "native", n["values"], name)
                aw = resolve_expected(row["expected"], ne.get("oracle"), ae.get("oracle"),
                                      "actual", a["values"], name)
            except (TypeError, KeyError, ValueError) as e:
                errors.append(f"{label} missing independent oracle: {e}")
            nstatus = "value checked" if matches(nv, nw) else "not run" if nv is None else "failed"
            if nstatus != "value checked":
                errors.append(f"native {label}: expected {criterion_text(nw)}, actual {nv}")
            exact = known.get((label, args.mode))
            fault, stall = a.get("fault"), a.get("stall")
            observed = (str(av) if av is not None else fault["observed"] if fault else
                        stall["observed"] if stall else
                        f"exit:{arc}" if arc is not None else None)
            if matches(av, aw) and nstatus == "value checked":
                status = "value checked"
                if exact:
                    errors.append(f"{args.mode} {label}: known failure unexpectedly passed")
            elif nstatus == "value checked" and aw is not None and exact and (
                    exact[0] == known_expected_text(row, aw) and exact[1] == observed and
                    (av is not None or stall or (len(g["rows"]) == 1 and arc != exit_value(g) and
                     ((arc is not None and not ae.get("execution_error")) or fault)))):
                status = "known wrong"
                matched.add((label, args.mode))
                if av is None:
                    known_exit = True
                    if (fault or stall) and ae.get("execution_error") in aerrors:
                        aerrors.remove(ae["execution_error"])
            else:
                status = "not run" if av is None else "failed"
                errors.append(f"{args.mode} {label}: expected {criterion_text(aw)}, actual {observed}")
            rows.append(dict(row, native_expected=nw, actual_expected=aw, native=nv, actual=av,
                             native_status=nstatus, status=status, observed=observed))
        expected_exit = exit_value(g)
        native_exit_status = "value checked" if nrc == expected_exit else "not run" if nrc is None else "failed"
        actual_exit_status = "value checked" if arc == expected_exit else "not run" if arc is None else "failed"
        exit_label = "@exit/" + name
        exact_exit = known.get((exit_label, args.mode))
        if native_exit_status != "value checked":
            nerrors.append(f"exit expected {expected_exit} actual {nrc}")
        if actual_exit_status == "value checked" and exact_exit:
            aerrors.append("known exit unexpectedly passed")
        elif actual_exit_status != "value checked":
            if (native_exit_status == "value checked" and exact_exit and arc is not None
                    and not ae.get("execution_error") and exact_exit[:2] ==
                    (str(expected_exit), f"exit:{arc}")):
                actual_exit_status = "known wrong"
                matched.add((exit_label, args.mode))
            elif (native_exit_status == "value checked" and exact_exit and a.get("stall") and
                    a["stall"]["completed"] == a["stall"]["scheduled"] and
                    exact_exit[:2] == (str(expected_exit), a["stall"]["observed"])):
                # Every value arrived, only the exit did not.
                actual_exit_status = "known wrong"
                matched.add((exit_label, args.mode))
                aerrors.remove(ae["execution_error"])
            elif not known_exit:
                aerrors.append(f"exit expected {expected_exit} actual {arc}")
            else:
                actual_exit_status = "known wrong"
        if args.mode == "two-gear" and name in heavy_groups and not ae.get("heavy"):
            aerrors.append("no heavy SVC region evidence")
        errors.extend(f"native {name}: {error}" for error in nerrors)
        errors.extend(f"{args.mode} {name}: {error}" for error in aerrors)
        group_reports[name] = {"expected_exit": expected_exit, "native_exit": nrc, "actual_exit": arc,
                               "native_exit_status": native_exit_status, "actual_exit_status": actual_exit_status,
                               "native_errors": nerrors, "actual_errors": aerrors,
                               "heavy": ae.get("heavy"), "guest_fault": a.get("fault"),
                               "core_pattern": ae.get("core_pattern"), "timeout_state": ae.get("timeout_state"),
                               "native_kernel": ne.get("kernel"), "actual_kernel": ae.get("kernel"),
                               "native_oracle": ne.get("oracle"), "actual_oracle": ae.get("oracle")}
        if name in QUEUE_GROUPS:
            for side, entry in (("native", ne), ("actual", ae)):
                group_reports[name][side + "_queue_attempts"] = entry.get("queue_attempts")
                group_reports[name][side + "_queue_attempt_count"] = entry.get("queue_attempt_count")
        if name == "allowed-cpu":
            group_reports[name].update(native_secondary_cpu=nsecondary, actual_secondary_cpu=asecondary)
        if name == "signal-registers-all":
            group_reports[name].update(native_saved_x0=n["saved_x0"], actual_saved_x0=a["saved_x0"])
        if name == "signal-self-resethand":
            group_reports[name].update(native_reset_action=n["reset_action"], actual_reset_action=a["reset_action"])
        if name == "file-stat-symlink":
            group_reports[name].update(native_symlink_atime=n["symlink_atime"], actual_symlink_atime=a["symlink_atime"])
        if g["litmus_kernels"]:
            group_reports[name]["litmus_kernels"] = g["litmus_kernels"]
        if g["smc"]:
            group_reports[name].update(smc=g["smc"], stage_timeout=a.get("stall"))
        if name in STAGED:
            group_reports[name].update(stage_timeout=a.get("stall"))
        if ne.get("s2") or ae.get("s2"):
            group_reports[name].update(native_s2=ne.get("s2"), actual_s2=ae.get("s2"))
    stale = {key for key in known if key[1] == args.mode} - matched
    if stale: errors.append(f"known failure changed, passed, or not observed: {sorted(stale)}")
    output = {"mode": args.mode, "category": args.category or "all",
              "spec_sha256": digest(args.spec),
              "inventory_sha256": digest(args.inventory), "native_index_sha256": digest(args.native/"index.json")
              if (args.native/"index.json").is_file() else None, "groups": group_reports,
              "records": rows, "errors": errors}
    if args.result: write_json(args.result, output)
    for error in errors: print(f"MISMATCH {error}", file=sys.stderr)
    print(f"{args.mode}/{args.category or 'all'}: {sum(r['status']=='value checked' for r in rows)} values checked, "
          f"{sum(r['status']=='known wrong' for r in rows)} exact known wrong, "
          f"{len(errors)} unexpected errors; all {len(groups)} named cases evaluated")
    return 1 if errors else 0


def valid_observation(row, reference, mode, known, seen=None, group_report=None, side_values=None):
    if not row:
        return "not run"
    nw, aw = row.get("native_expected"), row.get("actual_expected")
    # Reconstruct each criterion against its same-side raw values and oracle.
    if seen is not None and group_report is not None:
        group = reference["group"]
        if group in QUEUE_GROUPS and group_report.get("queue_proof_valid") is not True:
            return "failed"
        if group == "memory-code-warmed-rewrite" and (
                not has_code_rewrite_proof(group_report.get("native_oracle"), "native") or
                not has_code_rewrite_proof(group_report.get("actual_oracle"), mode)):
            return "failed"
        if group.startswith("smc-"):
            requirement = group_report.get("smc")
            if (not requirement or
                    not has_smc_proof(group_report.get("native_oracle"), "native", requirement) or
                    not has_smc_proof(group_report.get("actual_oracle"), mode, requirement)):
                return "failed"
        if group in ("signal-interrupt", "signal-restart-read") and (
                not has_blocked_read_proof(group_report.get("native_oracle")) or
                not has_blocked_read_proof(group_report.get("actual_oracle"))):
            return "failed"
        if group.startswith("litmus-") and group.endswith("-warmed"):
            kernels = group_report.get("litmus_kernels")
            if (not kernels or
                    not has_litmus_warm_proof(group_report.get("native_oracle"), "native", kernels) or
                    not has_litmus_warm_proof(group_report.get("actual_oracle"), mode, kernels)):
                return "failed"
        if side_values is None:
            nvalues = {k: v.get("native") for k, v in seen.items() if k[0] == group}
            avalues = {k: v.get("actual") for k, v in seen.items() if k[0] == group}
        else:
            nvalues, avalues = side_values
        try:
            for side, observed, expected in (("native", nvalues, nw), ("actual", avalues, aw)):
                if reference["label"] == "signal-registers-all/rt_sigreturn/100/t0/r0":
                    receipt = group_report[side + "_saved_x0"]
                    clazz = saved_x0_class(receipt, group_report[side + "_oracle"])
                    if (receipt["getpid"] != observed[(group, 172, 100, 0, 0)] or
                            clazz != row.get(side)):
                        return "failed"
                if reference["label"] == "signal-self-resethand/rt_sigaction/8/t0/r0":
                    clazz = reset_action_class(group_report[side + "_reset_action"],
                                               group_report[side + "_oracle"])
                    if clazz != row.get(side) or clazz != observed[(group, 134, 8, 0, 0)]:
                        return "failed"
                if reference["label"] in ("file-stat-symlink/fstat/30/t0/r0",
                                          "file-stat-symlink/fstat/31/t0/r0"):
                    clazz = symlink_atime_class(group_report[side + "_symlink_atime"],
                                               group_report[side + "_oracle"])
                    if (clazz != row.get(side) or clazz != observed[(group, 80, 30, 0, 0)]
                            or clazz != observed[(group, 80, 31, 0, 0)]):
                        return "failed"
                if resolve_expected(reference["expected"], group_report["native_oracle"],
                                    group_report["actual_oracle"], side, observed, group) != expected:
                    return "failed"
        except (KeyError, TypeError, ValueError):
            return "failed"
    if not matches(row.get("native"), nw):
        return "not run" if row.get("native") is None else "failed"
    status = row.get("status")
    if status == "value checked" and matches(row.get("actual"), aw):
        return status
    label = reference["label"]
    entry = known.get((label, mode))
    if (status == "known wrong" and entry and entry[:2] ==
            (known_expected_text(reference, aw), row.get("observed")) and
            (row.get("actual") is None or str(row["actual"]) == row.get("observed"))):
        return status
    return "not run" if row.get("actual") is None else "failed"


def checked_covers(covers):
    if (not isinstance(covers, list) or not all(isinstance(item, str) for item in covers)
            or len(covers) != len(set(covers))):
        raise ValueError("Invalid baseline observation covers")
    return sorted(covers)


def observation_snapshot(spec):
    """Normalize the reviewed legacy flat B1 spec and named B2 cases.

    Preserve group, syscall/number, observation ID, real thread/round,
    exact expected criterion, covers and independent case exits. Formatting
    and the one-time schema migration are not semantic changes.
    """
    snapshots = {}
    def add(snapshot):
        key = observation_key(snapshot)
        if key in snapshots:
            raise ValueError(f"Duplicate observation baseline key {key}")
        snapshots[key] = snapshot

    if "cases" in spec:
        cases = spec["cases"]
    else:
        ex = spec["exit"]
        cases = {}
        for row in spec["records"]:
            name = row["group"]
            case = {"argument": str(row["selector"]), "exit": {"code": ex["expected"]},
                    "covers_exit": []}
            previous = cases.setdefault(name, case)
            if previous != case:
                raise ValueError(f"Inconsistent legacy case {name}")
        cases[ex["group"]] = {"argument": str(ex["selector"]),
                              "exit": {"code": ex["expected"]}, "covers_exit": ex["covers"]}
    for name, case in cases.items():
        add({"kind": "exit", "group": name, "argument": str(case["argument"]),
             "expected": case["exit"], "covers": checked_covers(case["covers_exit"])})
    for row in spec_records(spec):
        val = row["expected"]
        if isinstance(val, str): val = int(val, 0)
        add({"kind": "record", "group": row["group"], "syscall": row["syscall"],
             "nr": row["nr"], "case": row["case"], "thread": row.get("thread", 0),
             "round": row.get("round", 0), "label": row.get("label", f"{row['syscall']}/{row['case']}"),
             "expected": val, "covers": checked_covers(row["covers"])})
    return snapshots


def observation_key(snapshot):
    kind = snapshot["kind"]
    if kind == "record":
        required = {"kind", "group", "syscall", "nr", "case", "thread", "round",
                    "label", "expected", "covers"}
        key = (kind, snapshot["group"], snapshot["nr"], snapshot["case"],
               snapshot["thread"], snapshot["round"])
    elif kind == "exit":
        required = {"kind", "group", "argument", "expected", "covers"}
        key = kind, snapshot["group"]
    else:
        raise ValueError(f"Invalid observation kind {kind}")
    if set(snapshot) != required or checked_covers(snapshot["covers"]) != snapshot["covers"]:
        raise ValueError(f"Invalid or noncanonical observation snapshot {key}")
    return key


def observation_title(snapshot):
    if snapshot["kind"] == "exit":
        return "@exit/" + snapshot["group"]
    return (f"{snapshot['group']}/{snapshot['syscall']}/{snapshot['case']}"
            f"/t{snapshot['thread']}/r{snapshot['round']} (nr={snapshot['nr']})")


def change_entries(path):
    doc = read_json(path)
    if set(doc) != {"changes"} or not isinstance(doc["changes"], list):
        raise ValueError("Invalid observation change registry")
    entries = {}
    for entry in doc["changes"]:
        if (set(entry) != {"old", "replacements", "reason"}
                or not isinstance(entry["reason"], str) or not entry["reason"].strip()
                or not isinstance(entry["replacements"], list)):
            raise ValueError("Observation changes require exact old snapshot, replacements and a reason")
        key = observation_key(entry["old"])
        replacement_keys = [observation_key(row) for row in entry["replacements"]]
        if len(set(replacement_keys)) != len(replacement_keys):
            raise ValueError(f"Duplicate observation replacement for {key}")
        # A reason or replacement-list reordering cannot revive the same
        # reviewed old/new allowance. Git history is the durable audit log.
        identity = json.dumps({"old": entry["old"],
                               "replacements": sorted(entry["replacements"],
                                                      key=lambda x: json.dumps(x, sort_keys=True))},
                              sort_keys=True)
        if identity in entries:
            raise ValueError(f"Duplicate observation change entry {key}")
        entries[identity] = entry
    return entries


def observation_regressions(previous_path, current_path, changes_path,
                            previous_changes_path):
    """Protect reviewed observations and heavy-evidence cases.

    Each allowance is new in this PR, exact, and reasoned. An allowance
    already in BASE never authorizes anything again. Leaving it in the
    registry is harmless and does not fail, so that one merged change does
    not turn every later, unrelated PR red until somebody deletes it.
    """
    previous_spec = read_json(previous_path)
    current_spec = read_json(current_path)
    previous = observation_snapshot(previous_spec)
    current = observation_snapshot(current_spec)
    old_heavy = set(previous_spec["heavy_groups"])
    new_heavy = set(current_spec["heavy_groups"])
    failures = []
    removed = old_heavy - new_heavy
    if removed:
        failures.append(f"Baseline heavy groups removed: {sorted(removed)}")
    old_kernels = warmed_litmus_requirements(previous_spec)
    new_kernels = warmed_litmus_requirements(current_spec)
    if any(new_kernels.get(name) != kernels for name, kernels in old_kernels.items()):
        failures.append("Baseline warmed litmus kernel requirements removed or changed")
    if code_rewrite_requirements(previous_spec) - code_rewrite_requirements(current_spec):
        failures.append("Baseline owned code rewrite proof requirement removed")
    new_smc = smc_requirements(current_spec)
    if any(new_smc.get(name) != item for name, item in smc_requirements(previous_spec).items()):
        failures.append("Baseline code-rewriting proof requirement removed or changed")
    inherited = change_entries(previous_changes_path)
    active = change_entries(changes_path)
    allowed = {}
    for identity, entry in active.items():
        key = observation_key(entry["old"])
        if identity in inherited:
            print(f"Inactive observation allowance, already merged: {observation_title(entry['old'])}")
            continue
        if previous.get(key) != entry["old"]:
            failures.append(f"Observation allowance is not for a current BASE observation: "
                            f"{observation_title(entry['old'])}")
            continue
        if key in allowed:
            raise ValueError(f"Duplicate observation change entry {key}")
        allowed[key] = entry
    used = set()
    for key, old in previous.items():
        now = current.get(key)
        if now == old:
            continue
        entry = allowed.get(key)
        title = observation_title(old)
        if entry is None:
            action = "removed" if now is None else "changed"
            failures.append(f"Baseline observation {action}: {title}")
            continue
        used.add(key)
        replacements = {observation_key(row): row for row in entry["replacements"]}
        if (any(current.get(k) != row for k, row in replacements.items()) or
                (now is not None and replacements.get(key) != now)):
            failures.append(f"Observation change allowance does not exactly match BASE/current: {title}")
            continue
        print(f"Explicit observation change for {title}: {entry['reason']}", flush=True)
    for key in allowed.keys() - used:
        failures.append(f"Unused observation change allowance: {observation_title(allowed[key]['old'])}")
    if not failures:
        print(f"BASE observation gate: {len(previous)} previous records/exits protected; "
              f"{len(current)} current; {len(used)} exact reviewed change entries; "
              f"{len(old_heavy)} required heavy groups protected.")
    return failures


def observations(args):
    failures = observation_regressions(args.previous_expectations, args.spec,
                                      args.observation_changes, args.previous_changes)
    for error in failures:
        print(f"MISMATCH {error}", file=sys.stderr)
    return 1 if failures else 0


def summarize(args):
    records, _, syscalls, groups, catalog, heavy_groups = expected_spec(args.spec, args.inventory)
    known = known_failures(records, groups)
    categories = {g["category"] for g in groups.values()}
    shards = {(mode, cat) for mode in MODES for cat in categories}
    receipts, failures = {}, []
    if args.previous_expectations:
        if not args.observation_changes or not args.previous_changes:
            failures.append("Previous observation catalog requires both real BASE and current change registries")
        else:
            failures.extend(observation_regressions(args.previous_expectations, args.spec,
                                                    args.observation_changes, args.previous_changes))
    elif args.previous:
        failures.append("Previous pending baseline requires its exact observations")
    reports = {mode: {"groups": {}, "records": []} for mode in MODES}
    for path in sorted(args.reports.glob("programs-report-*/result.json")):
        try:
            report = read_json(path)
            mode, category = report["mode"], report["category"]
            key = mode, category
            if (key not in shards or key in receipts or
                    report["spec_sha256"] != digest(args.spec) or
                    report["inventory_sha256"] != digest(args.inventory)):
                raise ValueError(f"Bad report for {key}")
            if args.simulate_missing_shard == category and mode == MODES[0]:
                continue
            receipts[key] = report
            expected_groups = set(select_groups(groups, category))
            actual_groups = set(report["groups"])
            if actual_groups != expected_groups:
                failures.append(f"{mode}/{category}: incomplete or extra group report")
            merged = reports[mode]
            for name in actual_groups & expected_groups:
                if name in merged["groups"]:
                    failures.append(f"{mode}: duplicate case receipt {name}")
                merged["groups"][name] = report["groups"][name]
            for row in report["records"]:
                if row["group"] not in expected_groups:
                    failures.append(f"{mode}/{category}: unexpected record case {row['group']}")
                else:
                    merged["records"].append(row)
            failures += report["errors"]
            mutation = path.parent / "mutation-status.txt"
            if mode == "interpret-only" and (not mutation.is_file() or mutation.read_text().strip() != "1"):
                failures.append(f"{mode}/{category}: no negative-control receipt")
        except (OSError, KeyError, ValueError, TypeError) as error:
            failures.append(f"invalid report {path.name}: {error}")
    for mode, category in sorted(shards - receipts.keys()):
        failures.append(f"missing category report {mode}/{category}")
    if len({r.get("native_index_sha256") for r in receipts.values()}) != 1 or any(
            not r.get("native_index_sha256") for r in receipts.values()):
        failures.append("Native reference indices missing or inconsistent")
    if args.simulate_missing_group:
        report = reports.get(MODES[0])
        if not report or args.simulate_missing_group not in groups: raise ValueError("Invalid negative control")
        report["groups"].pop(args.simulate_missing_group, None)
        report["records"] = [row for row in report["records"] if row["group"] != args.simulate_missing_group]
        failures.append("negative control: removed one group report")

    cpu_lines = []
    proof_controls = []
    saved_x0_lines = []
    for mode, report in reports.items():
        hot = report["groups"].get("signal-hot")
        if hot is not None:
            if not has_hot_signal_proof(hot.get("native_oracle"), "native"):
                failures.append(f"{mode}: no native own-hot-loop proof")
            if not has_hot_signal_proof(hot.get("actual_oracle"), mode):
                failures.append(f"{mode}: no translated own-hot-loop proof")
            elif mode == "two-gear":
                # Execute the very same validator on a copy of the real
                # receipt, keeping marker, PID and observations intact but
                # removing the installed heavy-region evidence.
                corrupt = dict(hot["actual_oracle"])
                corrupt["hot-signal-proof"] = dict(corrupt["hot-signal-proof"], heavy=None)
                if has_hot_signal_proof(corrupt, mode):
                    failures.append("Negative control: missing hot-loop heavy proof was accepted")
                else:
                    proof_controls.append("two-gear: corrupted hot-loop receipt rejected (missing installed heavy region)")
        group = report["groups"].get("allowed-cpu")
        if group is not None:
            for side in ("native", "actual"):
                oracle = group.get(side + "_oracle")
                receipt = group.get(side + "_secondary_cpu") or {}
                receipt_errors = secondary_cpu_errors(oracle, receipt)
                failures.extend(f"{mode}/{side}: {error}" for error in receipt_errors)
                if mode == "interpret-only" and side == "actual" and not receipt_errors:
                    # No changes to the report or actual observation: corrupt
                    # a copy and require the normal gate to report failure.
                    corrupt = dict(receipt)
                    if receipt["status"] == "run":
                        corrupt["records"] = [0, 0]  # secondary pin must be nonzero
                    else:
                        corrupt["status"] = "run"  # unavailable must remain explicit
                    if not secondary_cpu_errors(oracle, corrupt):
                        failures.append("Negative control: corrupted secondary CPU receipt was accepted")
                    else:
                        proof_controls.append("interpret-only: corrupted second-CPU receipt rejected")
                cpu_lines.append(f"- {mode}/{side}: primary CPU "
                                 f"{(oracle or {}).get('values', {}).get('pinned-cpu')}; "
                                 f"secondary {json.dumps(receipt, sort_keys=True)}")
        frame = report["groups"].get("signal-registers-all")
        if frame is not None:
            for side in ("native", "actual"):
                receipt = frame.get(side + "_saved_x0")
                try:
                    clazz = saved_x0_class(receipt, frame.get(side + "_oracle"))
                    saved_x0_lines.append(f"- {mode}/{side}: raw x0={receipt['raw_x0']}; "
                                          f"actual getpid={receipt['getpid']}; class={clazz}")
                except (KeyError, TypeError, ValueError) as error:
                    failures.append(f"{mode}/{side}: invalid saved-x0 receipt: {error}")
    if len(proof_controls) != 2:
        failures.append("Missing one or more successful proof negative controls")

    warmed_lines, warmed_controls = [], []
    for name, g in groups.items():
        kernels = g["litmus_kernels"]
        if not kernels:
            continue
        for mode, report in reports.items():
            case = report["groups"].get(name, {})
            if case.get("litmus_kernels") != kernels:
                failures.append(f"{name}/{mode}: missing or changed exact kernel requirement receipt")
            native = case.get("native_oracle")
            actual = case.get("actual_oracle")
            if not has_litmus_warm_proof(native, "native", kernels):
                failures.append(f"{name}/{mode}: missing independent native warm-before-score proof")
            if not has_litmus_warm_proof(actual, mode, kernels):
                failures.append(f"{name}/{mode}: missing independent translated warm-before-score kernel proof")
                continue
            if mode != "two-gear":
                continue
            proof = actual["litmus-warm-proof"]
            for kernel in kernels:
                begin, end = litmus_span(actual, kernel)
                warmed_lines.append(f"- {name}/{kernel}: [0x{begin:x},0x{end:x}) covered by `{proof['installed'][kernel]}` before score")
            # Exercise each exact receipt: losing any whole access span must
            # produce a failed proof even if all actual values remain intact.
            corrupt = dict(actual)
            incomplete = dict(proof["installed"])
            incomplete.pop(kernels[0])
            corrupt["litmus-warm-proof"] = dict(proof, installed=incomplete)
            if has_litmus_warm_proof(corrupt, mode, kernels):
                failures.append(f"{name}: negative control accepted absent installed kernel")
            else:
                warmed_controls.append(f"- {name}: missing-kernel receipt rejected")

    rewrite_lines = []
    if "memory-code-warmed-rewrite" in groups:
        for mode, report in reports.items():
            case = report["groups"].get("memory-code-warmed-rewrite", {})
            native, actual = case.get("native_oracle"), case.get("actual_oracle")
            if not has_code_rewrite_proof(native, "native"):
                failures.append(f"{mode}: no independent native owned-code warm-before-rewrite proof")
            if not has_code_rewrite_proof(actual, mode):
                failures.append(f"{mode}: no independent translated owned-code warm-before-rewrite proof")
                continue
            if mode != "two-gear":
                continue
            proof = actual["code-rewrite-proof"]
            address = proof["address"]
            rewrite_lines.append(f"- two-gear: exact ordinary return span [0x{address:x},0x{address+8:x}) "
                                 f"covered before rewrite by {proof['installed']}")
            broken = dict(actual, **{"code-rewrite-proof": dict(proof, installed=None)})
            if has_code_rewrite_proof(broken, mode):
                failures.append("Owned code rewrite accepted missing installed-heavy proof")
            else:
                rewrite_lines.append("- negative control: removing installed span from actual receipt rejected")
    smc_lines = []
    for name, g in groups.items():
        requirement = g["smc"]
        if requirement is None:
            continue
        for mode, report in reports.items():
            case = report["groups"].get(name, {})
            if case.get("smc") != requirement:
                failures.append(f"{name}/{mode}: missing or changed code-rewriting requirement receipt")
            if not has_smc_proof(case.get("native_oracle"), "native", requirement):
                failures.append(f"{name}/{mode}: no independent native hot-code gate receipt")
            actual = case.get("actual_oracle")
            if not has_smc_proof(actual, mode, requirement):
                failures.append(f"{name}/{mode}: no installed-code proof before the rewrite")
                continue
            if SMC_TIERS[mode] is None:
                continue
            gates = actual["smc-proof"]["gates"]
            for number, gate in enumerate(gates, 1):
                smc_lines.append(f"- {name}, {mode}, gate {number}: [0x{gate['address']:x},"
                                 f"0x{gate['address'] + gate['length']:x}) covered by `{gate['installed']}`")
            # The same validator, on a copy without the last installed region.
            broken = dict(actual, **{"smc-proof": dict(
                actual["smc-proof"], gates=[*gates[:-1], dict(gates[-1], installed=None)])})
            if has_smc_proof(broken, mode, requirement):
                failures.append(f"{name}/{mode}: negative control accepted absent installed code")
            if requirement.get("distinct_addresses"):
                shared = gates[0]["address"]
                broken = dict(actual, values=dict(
                    actual["values"], **{f"smc-gate-{len(gates)}-address": shared}), **{
                    "smc-proof": dict(actual["smc-proof"], gates=[*gates[:-1], dict(
                        gates[-1], address=shared, installed=gates[0]["installed"])])})
                if has_smc_proof(broken, mode, requirement):
                    failures.append(f"{name}/{mode}: negative control accepted code of an earlier mapping")
    refs, refs_by_group, values_by_group = {}, {}, {}
    for mode, report in reports.items():
        seen, by_group = {}, {}
        for row in report["records"]:
            key = record_key(row)
            reference = records.get(key)
            if (key in seen or not reference or row["label"] != reference["label"]
                    or row["covers"] != reference["covers"]):
                failures.append(f"{mode}: invalid/duplicate value record {key}")
                continue
            seen[key] = row
            by_group.setdefault(key[0], {})[key] = row
        refs[mode], refs_by_group[mode] = seen, by_group
        # The exact per-group raw-value dictionaries are immutable during
        # aggregate validation; compute once instead of once per long round.
        values_by_group[mode] = {
            name: ({k: row.get("native") for k, row in rows.items()},
                   {k: row.get("actual") for k, row in rows.items()})
            for name, rows in by_group.items()
        }
    # An IC IVAU that did nothing would leave the value from before the rewrite.
    # Put it into a copy of each real row: the normal validator has to refuse it.
    for name, g in groups.items():
        for stale in (g["smc"] or {}).get("stale", []):
            key = (name, *stale["record"])
            for mode in MODES:
                row = refs.get(mode, {}).get(key)
                if row and row.get("status") == "value checked" and valid_observation(
                        dict(row, actual=stale["value"], observed=str(stale["value"])),
                        records[key], mode, known) != "failed":
                    failures.append(f"{name}/{mode}: negative control accepted a stale translation")
    # Summary-level negative control: a report can still contain the original
    # passing scored words, so require a genuinely clean final attempt too.
    # This changes only an in-memory copy of the receipt, never the artifact.
    if args.simulate_exhausted_requeue:
        name = "futex-cmp-requeue"
        case = reports["interpret-only"]["groups"][name]
        original = case["actual_queue_attempts"][-1]
        synthetic = []
        for number in range(1, 4):
            altered = dict(original, attempt=number,
                           records=[list(row) for row in original["records"]])
            for row in altered["records"]:
                if tuple(row[:4]) == (98, 47, 0, 0):
                    row[4] = 1
                elif tuple(row[:4]) == (98, 48, 0, 0):
                    row[4] = 0
            synthetic.append(altered)
        case["actual_queue_attempts"] = synthetic
        case["actual_queue_attempt_count"] = 3

    queue_lines = []
    for mode, report in reports.items():
        for name in QUEUE_GROUPS:
            case = report["groups"].get(name)
            if case is None:
                continue  # The missing-case gate already rejects this.
            valid = True
            sides = values_by_group.get(mode, {}).get(name, ({}, {}))
            for side, selected in zip(("native", "actual"), sides):
                history = case.get(side + "_queue_attempts")
                count = case.get(side + "_queue_attempt_count")
                problems = queue_history_errors(
                    name, groups[name], records, history, count, selected,
                    case.get(side + "_exit"),
                    (case.get(side + "_oracle") or {}).get("values", {}).get("pid"))
                if problems:
                    valid = False
                    case.setdefault(side + "_errors", []).extend(problems)
                    failures.extend(f"{mode}/{name}/{side}: {problem}" for problem in problems)
                if isinstance(history, list):
                    for attempt in history:
                        try:
                            values = queue_rows(name, attempt)
                            triplet = tuple(values.get((name, 98, n, 0, 0)) for n in (46, 47, 48))
                            queue_lines.append(
                                f"- {mode}/{name}/{side}: attempt {attempt['attempt']}/{count}, "
                                f"PID={attempt['pid']}, sleeping={values.get((name, 98, 55, 0, 0))}, "
                                f"(46,47,48)={triplet}, "
                                f"operations={values.get((name, 98, 56, 0, 0))}, "
                                f"returns={[values.get((name, 98, i, 0, 0)) for i in range(57, 60)]}, "
                                f"before-wait={[values.get((name, 98, i, 0, 0)) for i in range(60, 63)]}, "
                                f"{queue_attempt_status(name, groups[name], records, attempt)}")
                        except (KeyError, TypeError, ValueError):
                            queue_lines.append(f"- {mode}/{name}/{side}: invalid raw attempt")
            case["queue_proof_valid"] = valid
    feature_names = read_names(args.features)
    items = {name: [] for names in catalog.values() for name in names}
    items.update({name: [] for name in feature_names})
    exits = {name: [] for name in items}

    # Separate actual already-emitted receipts for these parent calls. Never
    # infer coverage by syscall number alone, nor modify baseline observations.
    aliases = {
        "syscall/rt_sigpending/blocked-standard-bit-and-clear": (("signal-mask-owned-extended", 136, 330, 0, 0), ("signal-mask-owned-extended", 136, 331, 0, 0), ("signal-mask-owned-extended", 136, 332, 0, 0), ("signal-mask-owned-extended", 136, 333, 0, 0)),
        "syscall/rt_sigpending/queued-realtime-bit-and-clear": (("signal-realtime-owned", 136, 380, 0, 0), ("signal-realtime-owned", 136, 381, 0, 0), ("signal-realtime-owned", 136, 382, 0, 0), ("signal-realtime-owned", 136, 383, 0, 0)),
        "syscall/wait4/owned-child-return-and-status": (("process-fork-owned", 260, 300, 0, 0), ("process-fork-owned", 260, 301, 0, 0)),
        "syscall/clone3/own-thread-created-parent-tid": (("smc-worker-rewrite-clone3", 435, 530, 0, 0), ("smc-worker-rewrite-clone3", 435, 531, 0, 0)),
    }
    for item, keys in aliases.items():
        if item not in items or not all(key in records for key in keys):
            failures.append(f"Missing original rows for former unsplit parent: {item}")
        else:
            items[item].extend(keys)
    for key, row in records.items():
        for item in row["covers"]:
            if item in items: items[item].append(key)
            else: failures.append(f"observation covers missing item {item}")
    for name, g in groups.items():
        for item in g["covers_exit"]:
            if item in exits: exits[item].append(name)
            else: failures.append(f"exit covers missing item {item}")

    statuses = {}
    measured, correct = set(), set()
    for item, keys in items.items():
        native_by_key = {key: [] for key in keys}
        for name in exits[item]: native_by_key["@exit/" + name] = []
        modes = []
        for mode in MODES:
            report, seen = reports.get(mode, {}), refs.get(mode, {})
            states = []
            for name in exits[item]:
                g = report.get("groups", {}).get(name)
                expected = exit_value(groups[name])
                if not g:
                    states.append("not run"); continue
                native = "value checked" if g.get("native_exit") == expected else "not run" if g.get("native_exit") is None else "failed"
                status = "value checked" if g.get("actual_exit") == expected else "not run" if g.get("actual_exit") is None else "failed"
                exact = known.get(("@exit/" + name, mode))
                if (native == "value checked" and status == "failed" and exact and
                        exact[:2] == (str(expected), f"exit:{g['actual_exit']}") and
                        g.get("actual_exit_status") == "known wrong"):
                    status = "known wrong"
                if g.get("native_errors"): native = "failed"
                if g.get("actual_errors") or g.get("expected_exit") != expected:
                    status = "failed"
                native_by_key["@exit/" + name].append(native)
                states.append(status)
            for key in keys:
                row = seen.get(key, {})
                g = report.get("groups", {}).get(records[key]["group"])
                if not row or not g:
                    states.append("not run"); continue
                native_by_key[key].append(row.get("native_status", "not run"))
                # Resolution only ever uses records from the same named
                # case. Preserve that exact set without rebuilding it by
                # scanning all thousands of other litmus rounds each time.
                status = valid_observation(row, records[key], mode, known,
                                           refs_by_group.get(mode, {}).get(key[0], {}), g,
                                           values_by_group.get(mode, {}).get(key[0]))
                if status == "known wrong" and str(row.get("observed")).startswith("guest-signal:"):
                    fault = g.get("guest_fault") or {}
                    if fault.get("observed") != row.get("observed") or fault.get("syscall_nr") != key[1]:
                        status = "failed"
                if status == "known wrong" and str(row.get("observed")).startswith(("stalled:", "crashed:")):
                    if (g.get("stage_timeout") or {}).get("observed") != row.get("observed"):
                        status = "failed"
                if mode == "two-gear" and records[key]["group"] in heavy_groups and not g.get("heavy"):
                    status = "failed"
                states.append(status)
            if not states or any(x == "not run" for x in states): modes.append("not run")
            elif any(x == "failed" for x in states): modes.append("failed")
            elif any(x == "known wrong" for x in states): modes.append("known wrong")
            elif all(x == "value checked" for x in states): modes.append("value checked")
            else: modes.append("not run")
        # Every constituent observation (including covered exits) needs real
        # native evidence from the same reference index. Other mode/shard
        # absence must not discard those independent measurements.
        observed_native = [x for values in native_by_key.values() for x in values]
        if "failed" in observed_native:
            nstate = "failed"
        elif native_by_key and all(values and all(x == "value checked" for x in values)
                                   for values in native_by_key.values()):
            nstate = "value checked"
        else:
            nstate = "not run"
        if nstate == "value checked" and all(x in ("value checked", "known wrong") for x in modes):
            measured.add(item)
            if all(x == "value checked" for x in modes): correct.add(item)
        statuses[item] = [nstate, *modes]

    # Reuse the separate ordinary display-name raw receipts instead of
    # silently leaving measured named cases pending. The self-image and
    # alternate-name items remain pending. Only this aggregate imports the helper;
    # the isolated main known-negative checker copy is unchanged.
    from importlib.util import module_from_spec, spec_from_file_location
    spec = spec_from_file_location("programs_ordinary_names", HERE / "argv0_fixture.py")
    names = module_from_spec(spec)
    spec.loader.exec_module(names)
    available = {mode for mode in MODES if (mode, "syscalls") in receipts}
    named, name_errors = names.linux_coverage_receipts(args.reports, available)
    failures.extend(name_errors)
    outside_problems = []
    for item, observed in named.items():
        if item not in items or items[item] or exits[item]:
            failures.append(f"Unexpected overlapping ordinary display-name coverage: {item}")
            continue
        statuses[item] = observed
        if observed == ["value checked"] * (1 + len(MODES)):
            measured.add(item)
            correct.add(item)

    # Tests outside this suite, and the upstream and whole programs that have
    # reports of their own. An item has exactly one source.
    outside = {}
    for item, state in d13_module("elsewhere").results(args.reports).items():
        outside[item] = ["elsewhere: " + ("value checked" if state == "passed" else "not measured")] * (1 + len(MODES))
        if state == "passed":
            measured.add(item)
            correct.add(item)
        else:
            outside_problems.append(f"{item}: {state}")
    whole, whole_errors = d13_module("upstream_programs").coverage(args.reports, HERE)
    failures.extend(whole_errors)
    for item, observed in whole.items():
        if item in outside:
            failures.append(f"Two sources outside this suite for one item: {item}")
        outside[item] = observed
        if all(state in ("value checked", "known wrong") for state in observed):
            measured.add(item)
            if set(observed) == {"value checked"}:
                correct.add(item)
        else:
            outside_problems.append(f"{item}: {observed}")
    for item, observed in outside.items():
        if item not in items or items[item] or exits[item] or item in named:
            failures.append(f"Unexpected overlapping coverage from outside this suite: {item}")
            continue
        statuses[item] = observed

    if args.previous_features:
        removed = read_names(args.previous_features) - feature_names
        if removed: failures.append(f"features.txt removed entries: {sorted(removed)}")
    # The migration is complete in main. Reject the old names rather than
    # translating them, which would let a later PR silently reuse them.
    retired = {
        "syscall/fcntl/F_SETLK-disjoint",
        "syscall/fcntl/F_SETLK-unlock",
        "syscall/fcntl/F_GETLK-self-owned",
    }
    old_items = set()
    if args.previous_catalog:
        old_catalog = read_json(args.previous_catalog)
        old_items = {v for values in old_catalog.values() for v in values}
        dropped = old_items - set(items)
        if dropped: failures.append(f"Subitem catalog removed entries: {sorted(dropped)}")
    if args.previous_features:
        old_items.update(read_names(args.previous_features))
    supported = {name for name, row in syscalls.items() if row["status"] == "supported"}
    unseen_parents = {f"syscall/{name}" for name in supported - catalog.keys()}
    remaining = (set(items) | unseen_parents | feature_names) - measured
    pending = read_names(args.pending)
    candidates = read_names(HERE / "candidates.txt")
    scheduled = {item for item in items if items[item] or exits[item]} | outside.keys() | named.keys()
    ready = candidates & measured
    from importlib.util import module_from_spec, spec_from_file_location
    inv_module = spec_from_file_location("d13_inventory", HERE / "d13_inventory.py")
    d13_inventory = module_from_spec(inv_module)
    inv_module.loader.exec_module(d13_inventory)
    excluded, accounting_errors = d13_inventory.reconciled(
        HERE / "out-of-scope.tsv", HERE / "pending-forms.tsv",
        set(items) | unseen_parents | feature_names, measured, pending, ready)
    failures.extend(accounting_errors)
    failures.extend(d13_inventory.candidate_errors(candidates, pending, scheduled))
    # A candidate may wait. Whatever is registered has to be there in every run.
    waiting = [problem for problem in outside_problems if problem.split(": ")[0] in candidates]
    failures.extend(problem for problem in outside_problems if problem not in waiting)
    remaining -= set(excluded)
    reused = retired & (set(items) | pending)
    if reused:
        failures.append(f"Retired subitem names must not be used again: {sorted(reused)}")
    if remaining != pending - ready:
        failures.append(f"unlisted not-run: {sorted(remaining-pending)}; "
                        f"measured but still pending: {sorted(pending-ready-remaining)}")
    if args.previous:
        if not args.previous_catalog:
            failures.append("Previous pending list requires its matching subitem catalog")
        previous = read_names(args.previous)
        retracted = pending & (old_items - previous)
        if retracted:
            failures.append(f"Previously measured subitems returned to pending: {sorted(retracted)}")
        # Allow newly registered children, even of a previously split parent;
        # the same PR must actually add them to the source-reconciled catalog.
        # Existing measured children and noncatalog arbitrary names never qualify.
        allowed_new = set(items) - old_items
        added = (pending - previous) - allowed_new
        if added:
            failures.append(f"New pending entries are not newly declared subitems: {sorted(added)}")
    # Use a copy of an actual round's observations to prove the new
    # ordered-IRIW same-round predicate rejects opposed read pairs, not
    # merely illegal individual values. Do not change any original receipt.
    litmus_negative = False
    ordered_group = "litmus-iriw-dmb"
    first_key = (ordered_group, 220, 200, 0, 1)
    second_key = (ordered_group, 220, 201, 0, 1)
    sample = refs_by_group.get("interpret-only", {}).get(ordered_group, {})
    if (sample.get(first_key, {}).get("status") == "value checked" and
            sample.get(second_key, {}).get("status") == "value checked"):
        corrupt = {key: row.get("actual") for key, row in sample.items()}
        corrupt[first_key] = corrupt[second_key] = 1 << 32
        criterion = resolve_expected(records[second_key]["expected"], None, None,
                                     "actual", corrupt, ordered_group)
        litmus_negative = not matches(corrupt[second_key], criterion)
    if not litmus_negative:
        failures.append("Negative control: ordered IRIW opposed reader pairs not rejected")

    complete = {name for name, sub in catalog.items() if set(sub) <= measured}
    complete_correct = {name for name, sub in catalog.items() if set(sub) <= correct}
    lines = ["# ARM64 program coverage", "", "## Exact known errors (measured, not correct)"]
    lines += [f"- {name}, {mode}: expected {expected}, actual {actual}; {reason}"
              for (name, mode), (expected, actual, reason) in sorted(known.items())] or ["None."]
    lines += ["", "## Unexpected failures"]
    lines += [f"- {error}" for error in dict.fromkeys(failures)] or ["None."]
    lines += ["", f"Fully measured syscall parents: **{len(complete)} / {len(supported)}**; "
              f"fully correct syscall parents **{len(complete_correct)} / {len(supported)}**; "
              f"measured subitems **{len(measured)}**, correct in all modes **{len(correct)}**, "
              f"pending or failed **{len(remaining)}**, excluded (not measured) **{len(excluded)}**.",
              "Representatives with required heavy SVC evidence: " + ", ".join(sorted(heavy_groups)) + ".",
              ""]
    lines += ["## Candidates measured in this run, not registered yet",
              "Take them out of candidates.txt, not-yet-tested.txt and pending-forms.tsv.", ""]
    lines += ["- " + item for item in sorted(ready)] or ["None."]
    lines += ["", "## Candidates that this run did not measure", ""]
    lines += ["- " + problem for problem in waiting]
    lines += [f"- {item}" for item in sorted(candidates - ready - {problem.split(": ")[0] for problem in waiting})]
    lines += [""] if candidates - ready else ["None.", ""]
    for mode in MODES:
        seen = refs.get(mode, {})
        states = [valid_observation(seen.get(key, {}), row, mode, known,
                                   refs_by_group.get(mode, {}).get(key[0], {}),
                                   reports[mode]["groups"].get(row["group"]),
                                   values_by_group.get(mode, {}).get(key[0]))
                  for key, row in records.items()]
        lines.append(f"- {mode}: {states.count('value checked')} correct returned values, "
                     f"{states.count('known wrong')} exact known wrong (not passes), "
                     f"{states.count('failed')} unexpected wrong, {states.count('not run')} missing values; "
                     f"{len(records)} scheduled observations plus {len(groups)} independent named-case exits.")
    lines += ["", "## Queued futex observations (all attempts, final clean required)"] + queue_lines
    lines += ["", "## Warmed ordinary own-code rewrite proof"] + rewrite_lines
    lines += ["", "## Code rewriting without mprotect: installed code before each rewrite"] + smc_lines
    lines += ["", "## Independently pinned getcpu observations"] + cpu_lines
    lines += ["", "## Saved x0 in ordinary self-signal receipts"] + saved_x0_lines
    lines += ["", "## Warmed litmus exact installed-heavy access spans"] + warmed_lines
    lines += ["", "## Warmed litmus proof negative controls"] + warmed_controls
    lines += ["", "## Proof negative controls"] + ["- " + proof for proof in proof_controls]
    if litmus_negative:
        lines.append("- interpret-only: corrupted ordered IRIW opposite reader pairs rejected")
    lines += ["", "## Finite classical litmus outcomes",
              "Pairs contain the complete two observed 32-bit words. IRIW shows both reader pairs.",
              "Distribution counts are observations, not equality criteria across machines or proofs of ordering.",
              "| Case | Side | Observed outcome counts |", "|---|---|---|"]
    def pair_text(value):
        if type(value) is not int:
            return "missing"
        return f"{(value >> 32) & 0xffffffff},{value & 0xffffffff}"
    for group in sorted(name for name in groups if name.startswith("litmus-")):
        rounds = sorted(key[4] for key in groups[group]["rows"] if key[1:4] == (220, 200, 0))
        native_mode = next((m for m in MODES if group in refs_by_group.get(m, {})), MODES[0])
        for mode, side in ((native_mode, "native"), *((m, "actual") for m in MODES)):
            seen = refs_by_group.get(mode, {}).get(group, {})
            counts = {}
            for rnd in rounds:
                outcome = pair_text(seen.get((group, 220, 200, 0, rnd), {}).get(side))
                if group.startswith("litmus-iriw-"):
                    outcome += " / " + pair_text(seen.get((group, 220, 201, 0, rnd), {}).get(side))
                counts[outcome] = counts.get(outcome, 0) + 1
            label = "native ARM" if side == "native" else mode
            distribution = "; ".join(f"{key}: {value}" for key, value in sorted(counts.items()))
            lines.append(f"| {group} | {label} | {distribution} |")
            if group == "litmus-sb-plain-warmed" and counts.get("0,0", 0) == 0:
                lines.append(f"| {group} | {label} | No 0,0 observed: low finite-sample sensitivity |")
    lines += ["", "| Item | Native ARM | interpret-only | lite-translate-or-interpret | two-gear (heavy not verified except marked) |",
              "|---|---|---|---|---|"]
    for name in sorted(syscalls):
        item = f"syscall/{name}"
        if name in catalog:
            sub = catalog[name]
            count = len(set(sub) & measured)
            parent = f"{count}/{len(sub)} measured" + ("; known wrong" if set(sub)&(measured-correct) else "")
            lines.append(f"| **{item}** | {parent} | {parent} | {parent} | {parent} |")
            for child in sub:
                states = statuses[child]
                if items[child] and all(records[key]["group"] in heavy_groups for key in items[child]) \
                        and states[-1] in ("value checked", "known wrong"):
                    states = [*states[:-1], states[-1]+" (heavy)"]
                lines.append("| " + child + " | " + " | ".join(states) + " |")
        else:
            status = "not run" if name in supported else syscalls[name]["status"]
            lines.append("| " + item + " | " + " | ".join(["not run", status, status, status]) + " |")
    for item in sorted(feature_names):
        lines.append("| " + item + " | " + " | ".join(statuses[item]) + " |")
    output = "\n".join(lines)+"\n"
    args.output.write_text(output, encoding="utf-8")
    print(output, end="")
    if failures: return 1
    print("Pending gate: exact match; no missing or stale listed coverage")
    return 0


def isolation(normal_path, negative_path, failed_group):
    normal, negative = read_json(normal_path), read_json(negative_path)
    if set(normal["groups"]) != set(negative["groups"]) or negative["groups"][failed_group]["actual_exit"] != 116:
        raise ValueError("Isolated process failure did not preserve all other groups")
    def other_rows(report):
        return {record_key(row): (row["native_status"], row["status"])
                for row in report["records"] if row["group"] != failed_group}
    if other_rows(normal) != other_rows(negative):
        raise ValueError("Independent process failure changed another observation's status")
    print(f"Negative control: {failed_group} failed; {len(normal['groups'])-1} other groups retained their evidence.")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    p = commands.add_parser("inventory"); p.add_argument("header", type=Path); p.add_argument("output", type=Path)
    p = commands.add_parser("run")
    for name in ("spec", "inventory", "probe", "cwd", "output"): p.add_argument(name, type=Path)
    p.add_argument("--mode", choices=("native", *MODES), required=True)
    p.add_argument("--runner", type=Path); p.add_argument("--root", type=Path)
    p.add_argument("--timeout", type=int, default=30)
    p.add_argument("--simulate-failure-group")
    p.add_argument("--category")
    p.add_argument("--diagnose-core", action="store_true", help="Hosted original piped-core-handler probes only")
    p = commands.add_parser("compare")
    for name in ("spec", "inventory", "native", "actual"): p.add_argument(name, type=Path)
    p.add_argument("--mode", choices=("native", *MODES), required=True)
    p.add_argument("--result", type=Path)
    p.add_argument("--category"); p.add_argument("--mutate-label")
    p.add_argument("--mutate-value", type=int, default=-1); p.add_argument("--mutate-exit")
    p = commands.add_parser("summarize")
    for name in ("spec", "inventory", "features", "pending", "reports", "output"): p.add_argument(name, type=Path)
    p.add_argument("--previous", type=Path); p.add_argument("--previous-features", type=Path)
    p.add_argument("--previous-catalog", type=Path); p.add_argument("--simulate-missing-group")
    p.add_argument("--simulate-missing-shard")
    p.add_argument("--simulate-exhausted-requeue", action="store_true")
    p.add_argument("--previous-expectations", type=Path)
    p.add_argument("--observation-changes", type=Path)
    p.add_argument("--previous-changes", type=Path)
    p = commands.add_parser("observations")
    p.add_argument("previous_expectations", type=Path)
    p.add_argument("spec", type=Path)
    p.add_argument("observation_changes", type=Path)
    p.add_argument("--previous-changes", type=Path, required=True)
    p = commands.add_parser("isolation")
    p.add_argument("normal", type=Path); p.add_argument("negative", type=Path); p.add_argument("group")
    args = parser.parse_args()
    try:
        if args.command == "isolation": return isolation(args.normal, args.negative, args.group)
        if args.command == "observations": return observations(args)
        if args.command == "inventory": inventory(args.header, args.output)
        elif args.command == "run": run_groups(args)
        elif args.command == "compare": return compare(args)
        else: return summarize(args)
    except (OSError, ValueError, KeyError, TypeError) as error:
        print(f"programs: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
