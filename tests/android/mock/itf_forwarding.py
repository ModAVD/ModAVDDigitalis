#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Call every OpenSL ES and OpenMAX AL interface method through the product.

A fake host library hands out complete interface tables. ARM64 code creates the
object, gets each interface from the product's GetInterface trampoline and calls
the methods through the table. The list of methods comes from the product's
registrations and has to be equal to the tables in the public headers; the
compiler takes the types from those headers. itf_common.h has the comparison.

The cases are candidates until checked.txt lists them. Known errors go into
../d12-known-wrong.json under the rules of ../d12_known.py.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess as sp
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
sys.path.insert(0, str(HERE))
from coverage import TABLE, not_tested_rows
from custom_forwarding import insert
import d12_audio
import d12_known

REPO = HERE.parents[2]
API = REPO / "src/native_bridge_support/android_api"
BT = REPO / "src/binary_translation"
TAG = "C_ITF"
VECTORS = 2
COMMON = "digitalis_ci_itf_common.h"
LIBS = {
    "libOpenSLES": {
        "p": "SL", "out": "digitalis_ci_itf_sl.cc", "suite": "DISABLED_DigitalisItfSl", "first_id": 0x100,
        "create": "slCreateEngine", "main": "sles_trampolines.cc",
        "override": "digitalis_sles_callback_overrides.cc",
        "headers": ("SLES/OpenSLES.h", "SLES/OpenSLES_Android.h", "SLES/OpenSLES_AndroidConfiguration.h")},
    "libOpenMAXAL": {
        "p": "XA", "out": "digitalis_ci_itf_xa.cc", "suite": "DISABLED_DigitalisItfXa", "first_id": 0x400,
        "create": "xaCreateEngine", "main": "maxal_translation.cc",
        "override": "digitalis_maxal_getinterface_override.cc",
        "headers": ("OMXAL/OpenMAXAL.h", "OMXAL/OpenMAXAL_Android.h")},
}
FILES = [COMMON, *(lib["out"] for lib in LIBS.values())]

# Negative controls: a changed input that has to be reported in exactly these
# words of both vectors. A number is the exact difference (exclusive or); None
# only requires a difference. Word 0 is the method, 2 the result, 3 the
# interface, and the other arguments follow. A control needs a method that is
# right without the change: if one of these goes into d12-known-wrong.json, move
# its control to a right method with a similar signature.
SIGN16 = 0xffffffffffff8000
CONTROLS = {
    "sign": ("itf:libOpenSLES:SLVolume::SetStereoPosition", "arg,1,8000", {4: SIGN16}),
    "upper-half": ("itf:libOpenSLES:SLRecord::SetPositionUpdatePeriod", "arg,1,ffff0000", {4: 0xffff0000}),
    "swapped": ("itf:libOpenSLES:SLEqualizer::SetBandLevel", "swap,1,2", {4: None, 5: None}),
    "stack-argument": ("itf:libOpenMAXAL:XAEngine::CreateMediaPlayer", "arg,8,1", {11: 1}),
    "other-method": ("itf:libOpenSLES:SLEnvironmentalReverb::SetRoomLevel", "slot,2,0", {0: None, 2: None}),
    "input-memory": ("itf:libOpenSLES:SLEnvironmentalReverb::SetEnvironmentalReverbProperties",
                     "input,1,0", {5: 1}),
    "output-memory": ("itf:libOpenSLES:SLObject::GetPriority", "output,2,0", {11: 1}),
    "result": ("itf:libOpenMAXAL:XASeek::SetLoop", "result,1,0", {2: 1}),
    "callback-argument": ("itf:libOpenSLES:SLAndroidBufferQueueItf::RegisterCallback", "callback,4,1", {11: 1}),
}


def no_comments(text):
    return re.sub(r"/\*.*?\*/|//[^\n]*", "", text, flags=re.S)


def product_texts(lib, api, bt):
    spec = LIBS[lib]
    return ((api / lib / "proxy" / spec["main"]).read_text(),
            (bt / "android_api" / lib / spec["override"]).read_text(),
            (api / lib / TABLE).read_text())


def excluded_rules():
    return [row[0] for row in not_tested_rows((HERE.parent / "not-tested.tsv").read_text(), "not-tested")
            if row[0].startswith("itf:")]


def is_excluded(key, rules):
    return any(key.startswith(rule[:-1]) if rule.endswith("*") else key == rule for rule in rules)


def interfaces(lib, main, override, rules):
    """Every interface that Android can hand out, with all its methods in the order of registration."""
    p = LIBS[lib]["p"]
    text = no_comments(main) + "\n" + no_comments(override)
    ids = {}
    selector = (r"isSLID\(\s*id\s*,\s*(SL_IID_\w+)\s*\)\s*\)\s*\{[^{}]*?\b(Register\w+Methods)\("
                if p == "SL" else r"\biid == (XA_IID_\w+)\s*\)\s*\{\s*(Register\w+Methods)\(")
    for iid, function in re.findall(selector, text):
        if function in ids:
            raise ValueError(f"{lib}: two interface IDs for {function}")
        ids[function] = iid
    result = []
    for function, itf, body in re.findall(
            r"^void (Register\w+Methods)\((?:Guest_)?(\w+Itf) itf\) \{\n(.*?)^\}", text, re.M | re.S):
        rows = re.findall(r"\bREGISTER_(?:CUSTOM_)?TRAMPOLINE\(\s*(\w+)\s*,\s*(\w+)\s*\)", body)
        if not rows or len({method for _, method in rows}) != len(rows):
            raise ValueError(f"{lib}: empty or repeated registration in {function}")
        keys = [f"itf:{lib}:{prefix}::{method}" for prefix, method in rows]
        out = [is_excluded(key, rules) for key in keys]
        if any(out):
            if not all(out):
                raise ValueError(f"{lib}: {itf} is only partly in not-tested.tsv")
            continue
        iid = None if itf == p + "ObjectItf" else ids.get(function)
        if iid is None and itf != p + "ObjectItf":
            raise ValueError(f"{lib}: no interface ID leads to {function}")
        result.append({"itf": itf, "iid": iid,
                       "methods": [(key, prefix, method) for key, (prefix, method) in zip(keys, rows)]})
    if len({row["itf"] for row in result}) != len(result) or p + "ObjectItf" not in {row["itf"] for row in result}:
        raise ValueError(f"{lib}: missing or repeated interface")
    return result


def all_interfaces(api=API, bt=BT):
    rules = excluded_rules()
    return {lib: interfaces(lib, *product_texts(lib, api, bt)[:2], rules) for lib in LIBS}


def cases(found=None):
    """What this job calls and compares. The D12 cases already cover the others."""
    result = {}
    for lib, rows in (found or all_interfaces()).items():
        for row in rows:
            for key, prefix, method in row["methods"]:
                if key in d12_audio.ALL:
                    continue
                if key in result:
                    raise ValueError(f"Repeated interface method: {key}")
                result[key] = {"suite": LIBS[lib]["suite"], "test": f"{prefix}_{method}", "vectors": VECTORS}
    return result


def header_tables(texts):
    """Fields of every interface table: name and parameter list, in the order of the header."""
    result = {}
    for text in texts:
        for name, body in re.findall(r"\bstruct\s+((?:SL|XA)\w+Itf)_\s*\{(.*?)\}\s*;", no_comments(text), re.S):
            fields = [(field, " ".join(params.split())) for field, params in re.findall(
                r"\(\s*(?:\w+\s+)?\*\s*(\w+)\s*\)\s*\(([^()]*)\)\s*;", body)]
            readable = name not in result and len(fields) == body.count(";")
            result[name] = fields if readable else None
    return result


def signatures(lib, rows, texts):
    """The product must register exactly the methods that the headers declare."""
    tables = header_tables(texts)
    result = {}
    for row in rows:
        if not tables.get(row["itf"]):
            raise ValueError(f"{lib}: missing, repeated or unreadable table in the headers: {row['itf']}")
        fields = dict(tables[row["itf"]])
        registered = {method: key for key, _, method in row["methods"]}
        if fields.keys() != registered.keys():
            raise ValueError(f"{lib}: {row['itf']}: header and registration differ: "
                             f"{sorted(fields.keys() ^ registered.keys())}")
        result.update((key, fields[method]) for method, key in registered.items())
    return result


def interface_ids(lib, texts):
    p = LIBS[lib]["p"]
    names = sorted(set(re.findall(rf"\b{p}_IID_[A-Z0-9_]+\b", "\n".join(texts))))
    if not 0 < len(names) < 200:
        raise ValueError(f"{lib}: unexpected interface IDs")
    return names


def source(lib, rows, api, bt):
    spec = LIBS[lib]
    p, create = spec["p"], spec["create"]
    main, override, table = product_texts(lib, api, bt)
    # The whole product files are compiled. Only the entry point of the proxy
    # library is left out, and the names of the host library mean the fake one.
    include = '#include "trampolines_arm64_to_x86_64-inl.h"  // generated file NOLINT [build/include]\n'
    entry = f'DEFINE_INIT_PROXY_LIBRARY("{lib}.so")\n'
    product = insert(insert(main, include, table + "\n"), entry, "")
    names = interface_ids(lib, (main, override, table))
    covered = cases({lib: rows})
    out = [f'#include "{COMMON}"', *(f"#include <{header}>" for header in spec["headers"]),
           '#pragma clang diagnostic ignored "-Wdeprecated-declarations"',
           "namespace berberis {", "namespace {",
           f"const {p}InterfaceID_ itf_ids[] = {{"]
    # The product compares the contents of an ID in one library and its address in the other.
    out += [f"    {{0x{0x51000000 + i:x}u, 0x{0x1100 + i:x}, 0x{0x2200 + i:x}, 0x{0x3300 + i:x}, {{1, 2, 3, 4, 5, {i}}}}},"
            for i in range(len(names))]
    out += ["};", f"decltype(::{create}) ItfCreateEngine;", "}  // namespace", "}  // namespace berberis"]
    out += [f"#define {name} (&::berberis::itf_ids[{i}])" for i, name in enumerate(names)]
    out += [f"#define {create} ItfCreateEngine", override,
            "#undef REGISTER_TRAMPOLINE", "#undef REGISTER_CUSTOM_TRAMPOLINE", product, f"#undef {create}",
            "namespace berberis {", "namespace {", f"class {spec['suite']} : public TranslationTest {{}};",
            f"{p}result ItfGetInterface({p}ObjectItf self, const {p}InterfaceID iid, void* out) {{",
            f"  if (self != itf_tables<{p}ObjectItf>.self() || out == nullptr) return 2;"]
    for row in rows:
        if row["iid"]:
            out.append(f"  if (iid == {row['iid']}) {{ *static_cast<{row['itf']}*>(out) = "
                       f"itf_tables<{row['itf']}>.self(); return 0; }}")
    out += ["  return 12;", "}",
            f"{p}result ItfCreateEngine({p}ObjectItf* engine, {p}uint32 options, const {p}EngineOption*,",
            f"                         {p}uint32 interfaces, const {p}InterfaceID*, const {p}boolean*) {{",
            "  if (engine == nullptr || options != 0 || interfaces != 0) return 2;",
            f"  *engine = itf_tables<{p}ObjectItf>.self();", "  return 0;", "}",
            "GuestAddr ItfCreate() {",
            "  // The generated tables of the product, as the proxy loader gets them.",
            "  if (std::size(kKnownVariables) == 0) return kNullGuestAddr;",
            f'  return ItfCreateAddress(kKnownTrampolines, "{create}");', "}",
            "void ItfFillTables() {"]
    number, tests = spec["first_id"], []
    for row in rows:
        itf = row["itf"]
        out.append(f"  static_assert(sizeof({itf}_) == {len(row['methods'])} * sizeof(void*));")
        for key, prefix, method in row["methods"]:
            number += 1
            args = f"<{number}, decltype({itf}_::{method})>"
            if itf == p + "ObjectItf" and method == "GetInterface":
                host = "&ItfGetInterface"
            else:
                callback = key in covered and registers_callback(key)
                host = f"&{'ItfCallbackCase' if callback else 'ItfMethod'}{args}::Host"
            out.append(f"  itf_tables<{itf}>.table.{method} = {host};")
            if key not in covered:
                continue
            tests += [f"TEST_F({spec['suite']}, {covered[key]['test']}) {{", "  ItfFillTables();",
                      f"  const {itf} itf = ItfObtain<{p}ObjectItf, {itf}>(ItfCreate(), {row['iid'] or 'nullptr'});",
                      "  ASSERT_NE(itf, nullptr);",
                      f"  {'ItfCallbackCase' if registers_callback(key) else 'ItfCase'}{args}::Run(",
                      f'      "{key}", itf, offsetof({itf}_, {method}));', "}"]
    return "\n".join([*out, "}", *tests, "}  // namespace", "}  // namespace berberis", ""])


def registers_callback(key):
    return re.search(r"::Register\w*Callback$", key) is not None


def sources(found, api, bt):
    return {COMMON: (HERE / "itf_common.h").read_text(),
            **{LIBS[lib]["out"]: source(lib, rows, api, bt) for lib, rows in found.items()}}


def add_test_sources(text):
    # After remaining_forwarding.py, which adds the header directory.
    if '"frameworks/wilhelm/include"' not in text:
        raise ValueError("The test module lacks the OpenSL ES headers")
    anchor = '        "digitalis_ci_custom_window_test.cc",\n'
    return insert(text, anchor, anchor + "".join(f'        "{name}",\n' for name in FILES[1:]))


def prepare(top, out):
    bt = top / "frameworks/libs/binary_translation"
    api = top / "frameworks/libs/native_bridge_support/android_api"
    include = top / "frameworks/wilhelm/include"
    found = all_interfaces(api, bt)
    if cases(found) != cases():
        raise ValueError("The prepared sources register other interface methods than this checkout")
    declared = {}
    for lib, rows in found.items():
        declared.update(signatures(lib, rows, [(include / name).read_text() for name in LIBS[lib]["headers"]]))
    files = sources(found, api, bt)
    directory = bt / "android_api/digitalis_extra_proxy"
    hashes = {}
    for name, text in files.items():
        (directory / name).write_text(text)
        hashes[name] = hashlib.sha256(text.encode()).hexdigest()
    bp = directory / "Android.bp"
    bp.write_text(add_test_sources(bp.read_text()))
    plan = cases()
    out.write_text(json.dumps({"cases": plan, "fixture_sha256": hashes,
                               "signatures": {key: declared[key] for key in sorted(plan)}}, indent=2) + "\n")
    print(f"Interface methods: {len(plan)}, {VECTORS * len(plan)} planned vectors; "
          f"{len(declared)} methods in the tables, the same as in the headers")


def read_manifest(path):
    plan = json.loads(path.read_text())
    hashes = plan["fixture_sha256"]
    if (plan["cases"] != cases() or set(plan["signatures"]) != set(plan["cases"]) or set(hashes) != set(FILES)
            or any(not re.fullmatch(r"[0-9a-f]{64}", digest) for digest in hashes.values())):
        raise ValueError("Compiled interface fixtures differ from the selected cases")
    return plan


def measure(raw, key, spec, exit_code):
    return d12_known.host_result(raw, TAG, key, f"{spec['suite']}.{spec['test']}", spec["vectors"], exit_code)


def execute(root, spec, log, control=None):
    """Exit code and output of one case in a process of its own."""
    binary = root / "bin/berberis_arm64_host_tests"
    env = {k: v for k, v in os.environ.items() if k != "DIGITALIS_ITF_CONTROL"}
    env["LD_LIBRARY_PATH"] = str(root / "lib64")
    if control:
        env["DIGITALIS_ITF_CONTROL"] = control
    try:
        proc = sp.run([str(binary), "--gtest_color=no", "--gtest_also_run_disabled_tests",
                       f"--gtest_filter={spec['suite']}.{spec['test']}"], cwd=binary.parent, env=env,
                      text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT, timeout=60)
    except sp.TimeoutExpired as error:
        text = error.output or ""
        log.write_text((text.decode(errors="replace") if isinstance(text, bytes) else text) + f"\n{error}\n")
        raise ValueError(f"no end after {error.timeout} seconds") from error
    log.write_text(proc.stdout)
    return proc.returncode, proc.stdout


def control_problem(name, status, receipt):
    """None if the changed input was reported in exactly the planned words."""
    _, _, words = CONTROLS[name]
    if status != "mismatch":
        return f"reported as {status}"
    if [row["vector"] for row in receipt["vectors"]] != list(range(VECTORS)):
        return "a vector is missing"
    for row in receipt["vectors"]:
        if row["expected_length"] != row["actual_length"]:
            return "the lengths differ"
        found = {i: want ^ got for i, want, got in row["differences"]}
        if found.keys() != words.keys() or any(value is not None and found[i] != value for i, value in words.items()):
            return f"other words differ: {row['differences']}"
    return None


def run(root, manifest, out):
    plan = read_manifest(manifest)
    known, known_sha = d12_known.load()
    out.mkdir(parents=True, exist_ok=True)
    (out / "manifest.json").write_text(json.dumps(plan, indent=2) + "\n")
    rows = {}
    for key, spec in plan["cases"].items():
        row = rows[key] = {}
        try:
            row["exit"], raw = execute(root, spec, out / f"{spec['suite']}.{spec['test']}.txt")
            status, receipt = measure(raw, key, spec, row["exit"])
            row.update(status=status, receipt=receipt, verdict=d12_known.verdict(key, status, receipt, known))
            d12_known.describe(key, status, receipt, row["verdict"], known)
        except (ValueError, OSError) as error:
            row.update(status="error", receipt=None, verdict="error", diagnostic=str(error))
            print(f"{key}: {error}", file=sys.stderr)
    rejected = 0
    for name, (key, control, _) in CONTROLS.items():
        spec = plan["cases"][key]
        try:
            code, raw = execute(root, spec, out / f"control-{name}.txt", control)
            problem = control_problem(name, *measure(raw, key, spec, code))
        except (ValueError, OSError) as error:
            problem = str(error)
        rejected += problem is None
        print(f"Control {name}: {'rejected' if problem is None else 'NOT REJECTED: ' + problem}")
    (out / "results.json").write_text(json.dumps(
        {"known_wrong_sha256": known_sha, "rows": rows, "controls_rejected": rejected}, indent=2) + "\n")
    verdicts = [row["verdict"] for row in rows.values()]
    for lib in LIBS:
        mine = [row["verdict"] for key, row in rows.items() if key.startswith(f"itf:{lib}:")]
        print(f"{lib}: {mine.count('observed')}/{len(mine)} right, {mine.count('known-wrong')} known wrong")
    print(f"Interface methods: {verdicts.count('observed')}/{len(verdicts)}; controls: {rejected}/{len(CONTROLS)}")
    return any(value not in d12_known.ACCEPTED for value in verdicts) or rejected != len(CONTROLS)


def receipts(directory, accepted):
    """One row for each accepted case, from its raw output. The others are measured, but do not count yet."""
    plan = read_manifest(directory / "manifest.json")["cases"]
    rows = json.loads((directory / "results.json").read_text())["rows"]
    result = []
    for key, spec in plan.items():
        if key not in accepted:
            continue
        try:
            raw = (directory / f"{spec['suite']}.{spec['test']}.txt").read_text()
            status, _ = measure(raw, key, spec, rows[key].get("exit"))
            if rows[key].get("status") != status or rows[key].get("verdict") != status:
                raise ValueError(f"The stored result differs from its raw output: {key}")
            vectors = d12_known.read_vectors(raw, TAG, key, spec["vectors"])
            result.append(dict(entry=key, status=status, expected=[want for want, _ in vectors],
                               actual=[got for _, got in vectors]))
        except (ValueError, KeyError, OSError) as error:
            result.append(dict(entry=key, status="error", expected=None, actual=None, diagnostic=str(error)))
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="action", required=True)
    prep = sub.add_parser("prepare")
    prep.add_argument("top", type=Path)
    prep.add_argument("manifest", type=Path)
    job = sub.add_parser("run")
    job.add_argument("root", type=Path)
    job.add_argument("manifest", type=Path)
    job.add_argument("out", type=Path)
    args = parser.parse_args()
    if args.action == "prepare":
        prepare(args.top, args.manifest)
    else:
        raise SystemExit(run(args.root.resolve(), args.manifest, args.out))
