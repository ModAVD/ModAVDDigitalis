#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Prepare the original ordinary callbacks and two window chains in CI only.

The dedicated host test translation units use fake in-process platform
targets, not real services. Copy the actual prepared wrapper bodies and
chain helpers, verify their public ARM64 registrations and exact signatures,
and keep each raw value receipt independent of the scalar-forwarding batch.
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
from coverage import TABLE, array, cpp_text, extra_tables

# (outer params / return, callback params / return, number of independent vectors)
CALLBACKS = {
    "AChoreographer_postFrameCallback": (
        ["struct AChoreographer*", "callback", "void*"], "void",
        ["int64", "void*"], "void", 2),
    "AChoreographer_postFrameCallbackDelayed": (
        ["struct AChoreographer*", "callback", "void*", "int64"], "void",
        ["int64", "void*"], "void", 2),
    "ALooper_addFd": (
        ["struct ALooper*", "int32", "int32", "int32", "callback", "void*"], "int32",
        ["int32", "int32", "void*"], "int32", 3),
    "AInputQueue_attachLooper": (
        ["struct AInputQueue*", "struct ALooper*", "int32", "callback", "void*"], "void",
        ["int32", "int32", "void*"], "int32", 3),
    "ASensorManager_createEventQueue": (
        ["struct ASensorManager*", "struct ALooper*", "int32", "callback", "void*"],
        "struct ASensorEventQueue*", ["int32", "int32", "void*"], "int32", 3),
    "AStorageManager_mountObb": (
        ["struct AStorageManager*", "unsigned char8 const*", "unsigned char8 const*",
         "callback", "void*"], "void", ["unsigned char8 const*", "int32 const", "void*"],
        "void", 2),
    "AStorageManager_unmountObb": (
        ["struct AStorageManager*", "unsigned char8 const*", "int32 const", "callback", "void*"],
        "void", ["unsigned char8 const*", "int32 const", "void*"], "void", 2),
}
WINDOWS = {
    "libandroid": "kDigitalisANativeWindowLockOverrideForLibandroid",
    "libnativewindow": "kDigitalisANativeWindowLockOverride",
}
CALLBACK_SUITE = "DISABLED_DigitalisCallbackForward"
WINDOW_SUITE = "DISABLED_DigitalisWindowForward"


def cases():
    rows = {f"forward:libandroid:{symbol}": dict(
        suite=CALLBACK_SUITE, test=symbol, vectors=spec[-1], words=14)
        for symbol, spec in CALLBACKS.items()}
    rows.update({f"forward:{lib}:ANativeWindow_lock": dict(
        suite=WINDOW_SUITE, test=lib, vectors=9, words=40) for lib in WINDOWS})
    return rows


def selected():
    return set(cases())


def callback_keys():
    return {f"forward:libandroid:{symbol}" for symbol in CALLBACKS}


def window_keys():
    return {f"forward:{lib}:ANativeWindow_lock" for lib in WINDOWS}


def one(pattern, text, label, flags=re.M | re.S):
    matches = re.findall(pattern, text, flags)
    if len(matches) != 1:
        raise ValueError(f"{label}: expected exactly one matching source definition, got {len(matches)}")
    return matches[0]


def api_function(api, name):
    decl = api["types"][api["symbols"][name]["type"]]
    if decl["kind"] != "function" or decl["has_variadic_args"]:
        raise ValueError(f"Unexpected function kind for {name}")
    return decl


def verify_callback(api, name):
    params, ret, callback_params, callback_ret, _ = CALLBACKS[name]
    decl = api_function(api, name)
    actual_params = list(decl["params"])
    if len(actual_params) != len(params):
        raise ValueError(f"Wrong callback parameter count: {name}")
    index = params.index("callback")
    pointer = api["types"][actual_params[index]]
    callback = api["types"][pointer["pointee_type"]]
    if (pointer["kind"] != "pointer" or pointer["size"] != 64
            or callback["kind"] != "function" or callback["has_variadic_args"]
            or callback["params"] != callback_params or callback["return_type"] != callback_ret):
        raise ValueError(f"Wrong callback pointee signature: {name}")
    actual_params[index] = "callback"
    if actual_params != params or decl["return_type"] != ret:
        raise ValueError(f"Wrong outer callback wrapper signature: {name}")


def insert(text, marker, value):
    if text.count(marker) != 1:
        raise ValueError(f"Fixture marker changed: {marker}")
    return text.replace(marker, value)


def callback_source(api_root, overrides):
    proxy = api_root / "libandroid/proxy"
    table = array(cpp_text(api_root / "libandroid" / TABLE), "KnownTrampoline", "kKnownTrampolines")
    abi = json.loads((proxy / "api_arm64.json").read_text())
    source = (proxy / "libandroid_trampolines.cc").read_text()
    helper = one(r"^typedef int \(\*ALooper_callbackFunc\)\(int fd, int events, void\* data\);"
                 r"\s*template\s*<[^>]+>\s*ALooper_callbackFunc WrapLooperCallback\([^\n]*\)"
                 r"\s*\{.*?^\}", source, "WrapLooperCallback")
    wrappers = []
    for symbol in CALLBACKS:
        thunk = "DoCustomTrampoline_" + symbol
        registration = rf'\{{\s*"{symbol}"\s*,\s*{thunk}\s*,\s*reinterpret_cast<void\*>\(DoBadThunk\)\s*\}}'
        one(registration, table, symbol + " registration")
        if symbol in overrides.get("libandroid", set()):
            raise ValueError(f"Unexpected override of callback wrapper: {symbol}")
        verify_callback(abi, symbol)
        wrapper = one(rf"^void {thunk}\([^{{}}]*\)\s*\{{.*?^\}}", source, symbol + " wrapper")
        wrappers.append(wrapper)
    fixture = (HERE / "custom_callback_test.cc").read_text()
    fixture = insert(fixture, "// @LOOPER_HELPER@", helper)
    return insert(fixture, "// @CALLBACK_WRAPPERS@", "\n\n".join(wrappers))


def window_source(api_root, bt, overrides):
    path = bt / "android_api/digitalis_extra_proxy/digitalis_extra_libnativewindow_trampolines.cc"
    text = path.read_text()
    fixture = (HERE / "custom_window_test.cc").read_text()
    # These are the original typed buffer structures, layout logic, ordinary
    # allocator query, chain handler and both real table entries. Only the
    # lookup of named fake test targets is substituted in this test TU.
    source = one(r"^(struct ANativeWindowBuffer \{.*?)(?=^const KnownTrampoline "
                 r"kDigitalisExtraLibnativewindowTrampolines\[\])", text, "actual window chain")
    fixture = insert(fixture, "// @WINDOW_SOURCE@", source)
    for lib, table_name in WINDOWS.items():
        one(rf'REGISTER_DIGITALIS_EXTRA_TRAMPOLINE_OVERRIDES\(\s*"{lib}\.so"\s*,\s*{table_name}\s*\)',
            cpp_text(path), lib + " override registration")
        table = array(cpp_text(path), "KnownTrampoline", table_name)
        one(r'\{\s*"ANativeWindow_lock"\s*,\s*DoDigitalisANativeWindowLock\s*,\s*nullptr\s*\}',
            table, lib + " chain row")
        if "ANativeWindow_lock" not in overrides.get(lib, set()):
            raise ValueError(f"Missing reachable window override: {lib}")
        proxy = api_root / lib / "proxy"
        abi = json.loads((proxy / "api_arm64.json").read_text())
        decl = api_function(abi, "ANativeWindow_lock")
        if (decl["params"] != ["struct ANativeWindow*", "struct ANativeWindow_Buffer*", "struct ARect*"]
                or decl["return_type"] != "int32"):
            raise ValueError(f"Unexpected public ANativeWindow_lock signature: {lib}")
        primary = one(r'\{\s*"ANativeWindow_lock"\s*,\s*'
                      r'(GetTrampolineFunc<auto\(void\*, void\*, void\*\) -> int32_t>\(\))'
                      r'\s*,\s*reinterpret_cast<void\*>\(NULL\)\s*\}',
                      array(cpp_text(api_root / lib / TABLE), "KnownTrampoline", "kKnownTrampolines"),
                      lib + " window primary")
        fixture = insert(fixture, f"/* @{lib.upper()}_PRIMARY@ */", primary)
    return fixture


def add_test_sources(text):
    # Existing host-supported companion test-only library. No shipping
    # module or source file is modified.
    marker = '    name: "libberberis_digitalis_extra_proxy_arm64_unit_tests",'
    if text.count(marker) != 1:
        raise ValueError("Custom forwarding host test library changed")
    before, tail = text.split(marker)
    body, end, rest = tail.partition("\n}\n")
    if not end:
        raise ValueError("Custom forwarding host test library malformed")
    body = insert(body, '        "camera2ndk_shared_capture_callbacks_test.cc",',
                  '        "camera2ndk_shared_capture_callbacks_test.cc",\n'
                  '        "digitalis_ci_custom_callback_test.cc",\n'
                  '        "digitalis_ci_custom_window_test.cc",')
    if '        "jni_headers",' not in body:
        body = insert(body, '        "berberis_test_utils_headers",',
                      '        "berberis_test_utils_headers",\n        "jni_headers",')
    return before + marker + body + end + rest


def prepare(top, out):
    bt = top / "frameworks/libs/binary_translation"
    api = top / "frameworks/libs/native_bridge_support/android_api"
    _, overrides = extra_tables(bt)
    directory = bt / "android_api/digitalis_extra_proxy"
    fixtures = {
        "digitalis_ci_custom_callback_test.cc": callback_source(api, overrides),
        "digitalis_ci_custom_window_test.cc": window_source(api, bt, overrides),
    }
    hashes = {}
    for filename, source in fixtures.items():
        (directory / filename).write_text(source)
        hashes[filename] = hashlib.sha256(source.encode()).hexdigest()
    bp = directory / "Android.bp"
    bp.write_text(add_test_sources(bp.read_text()))
    out.write_text(json.dumps({"cases": cases(), "fixture_sha256": hashes}, indent=2) + "\n")
    print(f"Custom forwards: {len(cases())} registered keys, {sum(x['vectors'] for x in cases().values())} planned vectors")


def parse_case(raw, key):
    spec = cases()[key]
    seen = {}
    for line in raw.splitlines():
        if not line.startswith("C_CUSTOM\t"):
            continue
        cols = line.split("\t")
        if (len(cols) != 5 or cols[1] != key or not cols[2].isdecimal()
                or not re.fullmatch(r"(?:[0-9a-f]+,)+", cols[3])
                or not re.fullmatch(r"(?:[0-9a-f]+,)+", cols[4])):
            raise ValueError(f"Malformed custom receipt: {key}")
        vector = int(cols[2])
        if vector in seen or vector not in range(spec["vectors"]):
            raise ValueError(f"Wrong/duplicate vector: {key}")
        expected, actual = ([int(x, 16) for x in column.rstrip(",").split(",")] for column in cols[3:])
        if len(expected) != spec["words"] or len(actual) != spec["words"]:
            raise ValueError(f"Incomplete values: {key}")
        seen[vector] = expected, actual
    if set(seen) != set(range(spec["vectors"])):
        raise ValueError(f"Missing actual vectors: {key}")
    passage = f"{spec['suite']}.{spec['test']}"
    if not re.search(r"^\[\s*OK\s*\] " + re.escape(passage) + r" \(", raw, re.M):
        raise ValueError(f"Actual GTest success record absent: {key}")
    return [seen[i][0] for i in sorted(seen)], [seen[i][1] for i in sorted(seen)]


def read_manifest(path):
    manifest = json.loads(path.read_text())
    hashes = manifest["fixture_sha256"]
    if (manifest["cases"] != cases()
            or set(hashes) != {"digitalis_ci_custom_callback_test.cc", "digitalis_ci_custom_window_test.cc"}
            or any(not re.fullmatch(r"[a-f0-9]{64}", digest) for digest in hashes.values())):
        raise ValueError("Compiled custom fixtures differ from selected cases")
    return manifest


def run(root, manifest, out):
    plan = read_manifest(manifest)
    out.mkdir(parents=True, exist_ok=True)
    (out / "manifest.json").write_text(json.dumps(plan, indent=2) + "\n")
    binary = root / "bin/berberis_arm64_host_tests"
    env = dict(os.environ, LD_LIBRARY_PATH=str(root / "lib64"))
    statuses = {}
    for key, spec in cases().items():
        name = f"{spec['suite']}.{spec['test']}"
        log = out / (spec["test"] + ".txt")
        try:
            proc = sp.run([str(binary), "--gtest_color=no", "--gtest_also_run_disabled_tests",
                           f"--gtest_filter={name}"], cwd=binary.parent, env=env,
                          text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT, timeout=30)
            log.write_text(proc.stdout)
            exp, actual = parse_case(proc.stdout, key)
            if proc.returncode != 0 or exp != actual:
                raise ValueError(f"value mismatch or exit {proc.returncode}")
            statuses[key] = "observed"
        except (ValueError, OSError, sp.SubprocessError) as error:
            if not log.is_file():
                prefix = getattr(error, "output", None) or ""
                if isinstance(prefix, bytes):
                    prefix = prefix.decode(errors="replace")
                log.write_text(prefix + "\n" + str(error))
            statuses[key] = "error"
            print(f"{key}: {error}", file=sys.stderr)
    (out / "statuses.json").write_text(json.dumps(statuses, indent=2) + "\n")
    print(f"Custom forwards: {sum(v == 'observed' for v in statuses.values())}/{len(cases())}")
    return any(s != "observed" for s in statuses.values())


def receipts(directory):
    read_manifest(directory / "manifest.json")
    states = json.loads((directory / "statuses.json").read_text())
    if set(states) != selected() or any(v not in {"observed", "error"} for v in states.values()):
        raise ValueError("Missing or unknown custom forwarding status")
    results = []
    for key, spec in cases().items():
        try:
            expected, actual = parse_case((directory / (spec["test"] + ".txt")).read_text(), key)
            results.append(dict(entry=key, status=states[key], expected=expected, actual=actual))
        except (ValueError, OSError) as exc:
            results.append(dict(entry=key, status="error", expected=None, actual=None,
                                diagnostic=str(exc)))
    return results


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="action", required=True)
    prep = sub.add_parser("prepare")
    prep.add_argument("top", type=Path)
    prep.add_argument("manifest", type=Path)
    execute = sub.add_parser("run")
    execute.add_argument("root", type=Path)
    execute.add_argument("manifest", type=Path)
    execute.add_argument("out", type=Path)
    args = parser.parse_args()
    if args.action == "prepare":
        prepare(args.top, args.manifest)
    else:
        raise SystemExit(run(args.root.resolve(), args.manifest, args.out))

