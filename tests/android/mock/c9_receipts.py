#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exact CI-only raw value receipts for C9. Candidate measurements do not
become accepted coverage until reviewed and explicitly registered."""
import argparse
import collections
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess as sp
import sys
from concurrent.futures import ThreadPoolExecutor

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
sys.path.insert(0, str(HERE))
import d12_env
import d12_known
import extra_forwards
HEX = re.compile(r"(?:[0-9a-f]{1,16},)+")
GROUPS = ("jni", "egl0", "egl1", "vulkan")


def read_plan(path):
    plan = json.loads(path.read_text())
    cases = plan["cases"]
    if not cases or len(cases) != len(set(cases)):
        raise ValueError("Empty/duplicate C9 catalog")
    tests = [v["test"] for v in cases.values()]
    if len(tests) != len(set(tests)):
        raise ValueError("Duplicate C9 test path")
    for key, spec in cases.items():
        if not re.fullmatch(r"[a-zA-Z0-9_:]+", key):
            raise ValueError(f"Bad C9 case name {key}")
        if not re.fullmatch(r"DISABLED_[A-Za-z0-9_]+\.[A-Za-z0-9_]+", spec["test"]):
            raise ValueError(f"Bad C9 test identity {key}")
        if spec["vectors"] != 2:
            raise ValueError(f"Incorrect C9 vector count {key}")
    hashes = plan["fixture_sha256"]
    if not hashes or any(not re.fullmatch(r"[0-9a-f]{64}", digest) for digest in hashes.values()):
        raise ValueError("Missing compiled fixture-source digests")
    return plan


def parse(raw, key, spec, returncode):
    vectors, unsupported = {}, {}
    for line in raw.splitlines():
        if line.startswith("C9\t"):
            cols = line.split("\t")
            if len(cols) != 5 or cols[1] != key or cols[2] not in ("0", "1") or cols[2] in vectors:
                raise ValueError(f"Missing, extra, or duplicate C9 vectors: {key}")
            if not all(HEX.fullmatch(s) for s in cols[3:]):
                raise ValueError(f"Malformed full-width C9 values: {key}")
            pair = [[int(x, 16) for x in s[:-1].split(",")] for s in cols[3:]]
            if any(not row or row[0] != len(row)-1 or len(row)>512 for row in pair):
                raise ValueError(f"Incorrect C9 receipt word count: {key}")
            vectors[cols[2]] = pair
        elif line.startswith("C9_UNSUPPORTED\t"):
            cols = line.split("\t")
            if (len(cols) != 5 or cols[1] != key or cols[2] not in ("0", "1")
                    or cols[2] in unsupported or cols[3] not in ("0", "1", "2")
                    or cols[4] != "0" or not spec.get("lookup")):
                raise ValueError(f"Malformed unsupported C9 lookup: {key}")
            unsupported[cols[2]] = int(cols[3])
    ok = bool(re.search(r"^\[\s*OK\s*\] " + re.escape(spec["test"]) + r" \(", raw, re.M))
    failed = bool(re.search(r"^\[\s*FAILED\s*\] " + re.escape(spec["test"]) + r" \(", raw, re.M))
    if unsupported:
        if set(unsupported) != {"0","1"} or vectors or returncode != 0 or not ok:
            raise ValueError(f"Inconsistent unsupported C9 result: {key}")
        return {"entry": key, "status": "unsupported", "lookup_counts": unsupported, "exit": returncode}
    if set(vectors) != {"0","1"}:
        raise ValueError(f"Missing C9 value vectors: {key}")
    expected, actual = ([vectors[i][j] for i in ("0","1")] for j in (0,1))
    if expected == actual and returncode == 0 and ok:
        status = "observed"
    elif expected != actual and returncode == 1 and failed:
        status = "mismatch"
    else:
        raise ValueError(f"Unexpected C9 GTest exit/receipt: {key} ({returncode})")
    return {"entry": key, "status": status, "expected": expected, "actual": actual, "exit": returncode}


def validate_manifest(plan, group, inventory):
    sys.path.insert(0,str(HERE))
    from c9_jni import cases as jni_cases
    from c9_procs import cases as proc_cases, catalog, negative_specs
    expected = jni_cases() if group == "jni" else proc_cases(group)
    if plan["cases"] != expected:
        raise ValueError(f"Missing, extra, or changed {group} manifest entries")
    if inventory is not None:
        required=set(inventory.read_text().splitlines())
        selected=set(jni_cases()) | set(catalog())
        if not selected <= required:
            raise ValueError(f"Candidate source inventory differs: {sorted(selected-required)[:5]}")
    if group=="jni":
        controls={"negative:JNI_wrong_slot":{"test":"DISABLED_DigitalisC9Jni.negative_wrong_slot","vectors":2},
                  "negative:D12_env":{"test":"DISABLED_DigitalisC9Jni.env_wrong_receiver","vectors":2,"fault":"D12Env"},
                  **extra_forwards.CONTROLS}
    else:
        controls=negative_specs(group)
    if plan.get("negative")!=controls:
        raise ValueError("Missing, extra, or changed actual C9 ordinary negative tests")
    return plan


def negative_ok(row, spec):
    if row["status"] != "mismatch":
        return False
    fault=spec.get("fault","JNIIdentity")
    if fault not in {"D12Env","ExtraSwap","JNIIdentity","Identity","DropArg","ExtraArg","Width","SwapIntegers"}:
        return False
    if len(row["expected"])!=2 or len(row["actual"])!=2:
        return False
    for expected, actual in zip(row["expected"], row["actual"]):
        if fault == "DropArg":
            if actual[1:] != expected[1:-1] or actual[0] != expected[0]-1: return False
        elif fault == "ExtraArg":
            if actual[1:-1] != expected[1:] or actual[-1] != 0x9abc or actual[0] != expected[0]+1: return False
        else:
            if len(expected)!=len(actual): return False
            changes={i for i,(a,b) in enumerate(zip(expected,actual)) if a!=b}
            if fault=="D12Env" and changes!={2}: return False
            if fault=="ExtraSwap" and (changes!={2,3} or actual[2:4]!=expected[3:1:-1]): return False
            if fault=="Identity" and changes!={4,12}: return False
            if fault=="JNIIdentity" and changes!={8,len(expected)-1}: return False
            if fault=="Width":
                if len(changes)!=1: return False
                idx=next(iter(changes))
                if idx<13 or actual[idx] != (expected[idx]&0xffffffff): return False
            if fault=="SwapIntegers":
                slots=spec.get("slots",[])
                if (len(slots)!=2 or any(type(i) is not int or i<0 for i in slots)
                        or slots[0]==slots[1]): return False
                left,right=(13+i for i in slots)
                if (max(left,right)>=len(expected) or expected[left]==expected[right]
                        or changes!={left,right}
                        or actual[left]!=expected[right] or actual[right]!=expected[left]):
                    return False
    return True


def d12_verdicts(directory, plan, rows):
    """The D12 and extra table cases of this group against the known-wrong file, from each raw output.

    C9's own cases have no such file. Without an entry the verdict is the
    measured status, so a wrong value fails the group as well.
    """
    keys = sorted(set(plan["cases"]) & set(d12_env.cases() | extra_forwards.cases()))
    entries = d12_known.load()[0] if keys else {}
    verdicts = {}
    for key in keys:
        spec = plan["cases"][key]
        try:
            raw = (directory / (spec["test"] + ".txt")).read_text()
            status, receipt = d12_known.host_result(raw, "C9", key, spec["test"], spec["vectors"],
                                                    rows[key].get("exit"))
        except (ValueError, OSError) as error:
            print(f"{key}: {error}")
            verdicts[key] = "error"
            continue
        verdicts[key] = d12_known.verdict(key, status, receipt, entries)
        d12_known.describe(key, status, receipt, verdicts[key], entries)
    return verdicts


def execute(root, manifest, out, *, workers=4, group=None, inventory=None):
    plan = read_plan(manifest)
    if group is not None: validate_manifest(plan,group,inventory)
    out.mkdir(parents=True, exist_ok=True)
    (out / "manifest.json").write_text(json.dumps(plan, indent=2) + "\n")
    binary = root / "bin/berberis_arm64_host_tests"
    env = dict(os.environ, LD_LIBRARY_PATH=str(root / "lib64"))
    def one(item):
        key, spec = item
        name = spec["test"]
        log = out / (name + ".txt")
        proc = None
        try:
            proc = sp.run([str(binary), "--gtest_color=no", "--gtest_also_run_disabled_tests",
                           f"--gtest_filter={name}"], cwd=binary.parent, env=env,
                          text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT, timeout=60)
            log.write_text(proc.stdout)
            return parse(proc.stdout, key, spec, proc.returncode)
        except (ValueError, OSError, sp.SubprocessError) as error:
            if not log.is_file():
                prefix = getattr(error, "output", None) or ""
                if isinstance(prefix, bytes):
                    prefix = prefix.decode(errors="replace")
                log.write_text(prefix + "\n" + str(error))
            row = {"entry":key,"status":"error","diagnostic":str(error)}
            return row if proc is None else {**row, "exit": proc.returncode}
    with ThreadPoolExecutor(max_workers=workers) as pool:
        rows = list(pool.map(one, sorted(plan["cases"].items())))
    controls = []
    for key, spec in plan.get("negative", {}).items():
        result = one((key, spec))
        controls.append(result)
    (out / "results.json").write_text(json.dumps(rows, indent=2) + "\n")
    (out / "negative.json").write_text(json.dumps(controls, indent=2) + "\n")
    for row in rows:
        if row["status"] != "observed":
            print(row["entry"], row["status"], row.get("diagnostic", ""))
    counts = collections.Counter(row["status"] for row in rows)
    print("C9 candidate results:", dict(counts))
    verdicts = d12_verdicts(out, plan, {row["entry"]: row for row in rows})
    known = {key for key, result in verdicts.items() if result == "known-wrong"}
    wrong = [row["entry"] for row in rows
             if row["status"] in ("mismatch", "error") and row["entry"] not in known]
    wrong += [key for key, result in verdicts.items()
              if result not in d12_known.ACCEPTED and key not in wrong]
    if verdicts:
        print("D12 and extra table cases:", dict(collections.Counter(verdicts.values())))
    # Controls exercise an actual local fake-host wrong target. Demand an
    # actual failed comparison with both vector receipts, never a crash.
    controls_ok = (len(controls) == len(plan.get("negative", {})) and controls and
                   all(negative_ok(row, plan["negative"][row["entry"]]) for row in controls))
    print("C9 actual negative GTests:", sum(negative_ok(row, plan["negative"][row["entry"]]) for row in controls), "/", len(controls))
    return not controls_ok or bool(wrong)


def verify_raw(directory, declared):
    plan = read_plan(directory / "manifest.json")
    rows = json.loads((directory / "results.json").read_text())
    indexed = {r["entry"]:r for r in rows}
    if len(indexed) != len(rows) or set(indexed) != set(plan["cases"]):
        raise ValueError("Missing/extra C9 result in full candidate inventory")
    result = []
    for key in sorted(declared):
        spec = plan["cases"][key]
        raw = (directory / (spec["test"] + ".txt")).read_text()
        stored = indexed[key]
        row = parse(raw, key, spec, 0)
        if stored != row or row["status"] != "observed":
            raise ValueError(f"C9 accepted key lacks actual exact raw result: {key}")
        result.append(row)
    return result


# Cheap lexical guard for the generated fixture code. Discard comments
# and string/character literals; braces in those are not C++ scopes.
# Raw strings use their own closing delimiter. No C++ compiler is needed.
CPP_NON_CODE = re.compile(
    r'//[^\n]*|/\*[\s\S]*?\*/|R"([^\s()\\]{0,16})\([\s\S]*?\)\1"'
    r'|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\''
)
BAD_HEX_PLUS = re.compile(r'\b0[xX][0-9a-fA-F]*[eE]\+')


def validate_cpp_sources(files):
    for name, source in files.items():
        code = CPP_NON_CODE.sub(" ", source)
        depth = 0
        for brace in re.findall(r'[{}]', code):
            depth += 1 if brace == '{' else -1
            if depth < 0:
                raise ValueError(f"{name}: extra closing C++ brace")
        if depth:
            raise ValueError(f"{name}: {depth} unclosed C++ braces")
        if BAD_HEX_PLUS.search(code):
            raise ValueError(f"{name}: hex literal ending in e/E must be separated from +")
    return len(files)


def write_sources(directory, files):
    validate_cpp_sources(files)
    hashes = {}
    for name, source in files.items():
        (directory / name).write_text(source)
        hashes[name] = hashlib.sha256(source.encode()).hexdigest()
    return hashes


def write_plan(path, cases, negative, hashes, **extra):
    path.write_text(json.dumps(dict(cases=cases, negative=negative, fixture_sha256=hashes, **extra),
                               indent=2, sort_keys=True) + "\n")


def add_test_module(text, sources, *, headers=(), generated=(), include_dirs=(), cflags=()):
    marker = '    name: "libberberis_digitalis_extra_proxy_arm64_unit_tests",'
    if text.count(marker) != 1:
        raise ValueError("C9 host test module changed")
    pre, tail = text.split(marker)
    body, end, rest = tail.partition("\n}\n")
    if not end:
        raise ValueError("C9 host module incomplete")
    for field in ("srcs", "header_libs"):
        anchor = f"    {field}: ["
        if body.count(anchor) != 1:
            raise ValueError(f"C9 host module field changed: {field}")
        values = sources if field == "srcs" else headers
        body = body.replace(anchor, anchor + "".join(f'\n        "{v}",' for v in values))
    for field, values in (("generated_headers", generated), ("include_dirs", include_dirs), ("cflags", cflags)):
        if values:
            if field + ":" in body:
                raise ValueError(f"C9 host module already has {field}")
            body += '\n    ' + field + ': [' + ', '.join(f'"{v}"' for v in values) + '],'
    return pre + marker + body + end + rest


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--workers", type=int, default=4, choices=range(1,9))
    parser.add_argument("--group", choices=GROUPS, required=True)
    parser.add_argument("--inventory", type=Path, required=True)
    args = parser.parse_args()
    raise SystemExit(execute(args.root.resolve(), args.manifest, args.out, workers=args.workers, group=args.group, inventory=args.inventory))
