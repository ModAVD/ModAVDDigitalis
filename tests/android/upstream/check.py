#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run pinned upstream test cases independently on a new verified SDK AVD."""
import base64
import hashlib
import json
from pathlib import Path
import re
import subprocess as sp
import xml.etree.ElementTree as ET
from platform_health import restart_adbd
from . import resolve
from .inventory import case_key

# Independent values from the upstream Java case's original assertions.
JNI_VALUES = {
    "testReturnInt": [42], "testOnLoadCalled": [True], "testGetVersion": [True],
    "testJavaVMCorrespondsToJNIEnv": [True], "testRegisterNatives": [True, 84],
    "testCallStaticIntMethod": [84], "testCallStaticIntMethodA": [84],
    "testCallNativeCallJavaCallNative": [42], "testCallNativeMethodWith125Args": [5250],
}
ENTRIES = {"jni": "app:upstream-jni-tests", "apk": "app:ndk-tests-apk",
           "ndk": "program:ndk-program-tests-dynamic"}
REMOTE = "/data/local/tmp/digitalis-upstream-ci"


def checked_artifacts(root, suite):
    hashes = dict(line.split("  ", 1)[::-1] for line in (root / "SHA256SUMS").read_text().splitlines())
    artifact = {"ndk": "ndk_program_tests", "resolve": "resolve-probe", "jni": "jni-upstream.apk", "apk": "ndk-apk.apk"}[suite]
    required = {"manifest.json", "sources.json", artifact}
    if hashes.keys() != required:
        raise ValueError("Incomplete upstream fixture hashes")
    for name, digest in hashes.items():
        if hashlib.sha256((root / name).read_bytes()).hexdigest() != digest:
            raise ValueError(f"Bad upstream fixture hash {name}")
    manifest = json.loads((root / "manifest.json").read_text())
    if set(manifest["cases"]["jni"]) != JNI_VALUES.keys():
        raise ValueError("Upstream JNI source inventory changed; update independent assertion oracle")
    return manifest, hashes


def deferred_cases(cases):
    known = {case_key(suite, name) for suite in ("apk", "ndk") for name in cases[suite]}
    deferred = {}
    for line in Path(__file__).with_name("deferred.tsv").read_text().splitlines():
        if not line or line.startswith("#"):
            continue
        key, reason = line.split("\t", 1)
        if key not in known or key in deferred or not reason.strip():
            raise ValueError(f"Unknown, duplicate or unreasoned deferred upstream case: {key}")
        deferred[key] = reason
    return deferred


def active_names(manifest, suite):
    deferred = deferred_cases(manifest["cases"])
    return [name for name in manifest["cases"][suite] if case_key(suite, name) not in deferred]


def expected_rows(manifest, suite):
    if suite == "jni":
        return [{"case": name, "values": JNI_VALUES[name]} for name in active_names(manifest, suite)]
    return [{"case": name, "gtest": "passed"} for name in active_names(manifest, suite)]


def measurements(suite, rows):
    # The already complete upstream Java suite retains its aggregate result.
    # Partial GTest suites use separate original case identifiers, never
    # a blanket success. ../derived.py computes the two whole-suite items from them.
    if suite == "jni":
        return {ENTRIES[suite]: rows}
    return {case_key(suite, row["case"]): row for row in rows}


def decode_field(text, name):
    values = re.findall(r"^INSTRUMENTATION_RESULT: " + re.escape(name) + r"=([A-Za-z0-9+/=]+)$", text, re.M)
    if len(values) != 1:
        raise ValueError(f"missing/duplicate instrumentation {name}")
    return base64.b64decode(values[0], validate=True)


def check_maps(raw, native):
    text = raw.decode("utf-8", "replace")
    if ("/libberberis_arm64.so" not in text or "/libndk_translation.so" in text
            or native not in text):
        raise ValueError("Actual ARM64 instrumentation process does not map the verified bridge and JNI library")


def parse_jni(raw, case, names):
    if not re.search(r"^INSTRUMENTATION_CODE: -1$", raw, re.M):
        raise ValueError("JNI instrumentation failed")
    if re.findall(r"^INSTRUMENTATION_RESULT: case=(.*)$", raw, re.M) != [case]:
        raise ValueError("Wrong JNI case")
    if json.loads(decode_field(raw, "cases64")) != names:
        raise ValueError("Actual Java reflection inventory differs from pinned source")
    pairs = json.loads(decode_field(raw, "assertions64"))
    if not isinstance(pairs, list) or not pairs or any(set(p) != {"expected", "actual"} for p in pairs):
        raise ValueError("No complete upstream JNI typed assertions")
    expected = [p["expected"] for p in pairs]
    actual = [p["actual"] for p in pairs]
    if json.dumps(expected) != json.dumps(JNI_VALUES[case]):
        raise ValueError("Upstream expected values differ from independent host oracle")
    check_maps(decode_field(raw, "maps64"), "/libberberis_jni_tests.so")
    return {"case": case, "values": actual}


def parse_xml(raw, case):
    doc = ET.fromstring(raw)
    running = [elem for elem in doc.iter("testcase") if elem.attrib.get("status") == "run"]
    if len(running) != 1:
        raise ValueError(f"Expected exactly one actual gtest case, got {len(running)}")
    row = running[0]
    actual = f"{row.attrib.get('classname')}.{row.attrib.get('name')}"
    if actual != case or row.attrib.get("result") != "completed" or row.find("skipped") is not None or row.find("failure") is not None or row.find("error") is not None:
        raise ValueError(f"GTest case {case} missing, failed, disabled or skipped: {ET.tostring(row, encoding='unicode')[:500]}")
    return {"case": case, "gtest": "passed"}


def parse_list(raw):
    tests, group = [], None
    for line in raw.splitlines():
        if re.fullmatch(r"[A-Za-z0-9_]+\.", line.strip()):
            group = line.strip()
        elif group and re.fullmatch(r"\s+[A-Za-z0-9_]+\s*", line):
            tests.append(group + line.strip())
    if not tests or len(set(tests)) != len(tests):
        raise ValueError("Invalid actual GTest list")
    return sorted(tests)


def read_rows(directory, manifest, suite):
    """Independently re-read raw result files, never rely on a boolean pass bit."""
    states = json.loads((directory / "upstream-statuses.json").read_text())
    names = manifest["cases"][suite]
    if states.keys() != set(names):
        raise ValueError("Missing or duplicate upstream case inventory")
    active = active_names(manifest, suite)
    if any(states[case] != "deferred" for case in set(names) - set(active)):
        raise ValueError("Deferred case status changed; review its real result and pending registry")
    rows = []
    for case in active:
        try:
            if states[case] != "observed":
                raise ValueError(f"case result status: {states[case]}")
            raw = (directory / f"upstream-{case}.txt").read_text()
            if suite == "jni":
                row = parse_jni(raw, case, names)
            elif suite == "apk":
                if (not re.search(r"^INSTRUMENTATION_CODE: -1$", raw, re.M)
                        or re.findall(r"^INSTRUMENTATION_RESULT: native_code=(.*)$", raw, re.M) != ["0"]
                        or re.findall(r"^INSTRUMENTATION_RESULT: case=(.*)$", raw, re.M) != [case]):
                    raise ValueError("NDK APK instrumentation did not run requested test successfully")
                check_maps(decode_field(raw, "maps64"), "/libberberis_ndk_tests.so")
                row = parse_xml(decode_field(raw, "xml64"), case)
            else:
                row = parse_xml((directory / f"upstream-{case}.xml").read_bytes(), case)
            rows.append(row)
        except (ValueError, KeyError, OSError, ET.ParseError) as error:
            rows.append({"case": case, "error": str(error)})
    return rows


def run(root, out, suite, adb, stable_service, diagnostics):
    manifest, hashes = checked_artifacts(root, suite)
    (out / "upstream-manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    names = manifest["cases"][suite]
    if suite in {"jni", "apk"}:
        file = "jni-upstream.apk" if suite == "jni" else "ndk-apk.apk"
        pkg = "com.berberis.jnitests" if suite == "jni" else "com.example.ndk_tests"
        install = adb("install", "-t", root / file, timeout=120, log="upstream-install.txt")
        if "Success" not in install:
            raise ValueError("Upstream APK installation failed")
        info = adb("shell", "dumpsys", "package", pkg, log="upstream-package.txt")
        if re.findall(r"^\s*primaryCpuAbi=(\S+)$", info, re.M) != ["arm64-v8a"]:
            raise ValueError("Upstream APK is not ARM64")
    else:
        # The installed bridge belongs to this disposable SDK AVD; run the
        # actual dynamic ARM64 ELF as the ordinary shell, not as root.
        with (out / "upstream-unroot.txt").open("a", encoding="utf-8") as record:
            restart_adbd(adb, "unroot", record.write)
        adb("shell", "mkdir", REMOTE)
        adb("push", root / "ndk_program_tests", REMOTE + "/ndk_program_tests")
        adb("shell", "chmod", "755", REMOTE + "/ndk_program_tests")
        if adb("shell", "sha256sum", REMOTE + "/ndk_program_tests").split()[0] != hashes["ndk_program_tests"]:
            raise ValueError("Guest dynamic program differs from the built ARM64 fixture")
        actual_list = adb("shell", REMOTE + "/ndk_program_tests", "--gtest_list_tests",
                          timeout=60, log="upstream-actual-list.txt")
        if parse_list(actual_list) != names:
            raise ValueError("Actual dynamic NDK test inventory differs from pinned ARM64 sources")
    active = active_names(manifest, suite)
    reasons = deferred_cases(manifest["cases"])
    states = {name: "not-reached" if name in active else "deferred" for name in names}
    statuses = out / "upstream-statuses.json"
    statuses.write_text(json.dumps(states, indent=2) + "\n")
    for name in names:
        if name not in active:
            print(f"Pending upstream case {case_key(suite, name)}: {reasons[case_key(suite, name)]}", flush=True)
            continue
        log = f"upstream-{name}.txt"
        try:
            before = stable_service()
            if suite in {"jni", "apk"}:
                adb("shell", "am", "force-stop", pkg)
                args = ["shell", "am", "instrument", "-w", "-r", "-e", "case", name]
                if suite == "apk":
                    args += ["-e", "tests", ":".join(names)]
                adb(*args, f"{pkg}/.CiRunner", timeout=90, log=log)
            else:
                limit = 300 if name == "Signal.SignalStressTest" else 90
                # Every test has a unique XML path and isolated timed process.
                remote_xml = REMOTE + "/" + name + ".xml"
                adb("shell", "timeout", str(limit), REMOTE + "/ndk_program_tests",
                    "--gtest_color=no", "--gtest_also_run_disabled_tests",
                    f"--gtest_filter={name}", f"--gtest_output=xml:{remote_xml}",
                    timeout=limit + 30, log=log)
                adb("pull", remote_xml, out / f"upstream-{name}.xml", timeout=20)
            after = stable_service()
            if before != after:
                raise ValueError("Platform restarted during upstream test")
            states[name] = "observed"
        except (ValueError, OSError, sp.SubprocessError) as exc:
            states[name] = "error"
            if not (out / log).is_file():
                (out / log).write_text(str(exc))
            print(f"{suite}/{name}: {exc}", flush=True)
            diagnostics("upstream-" + name)
        statuses.write_text(json.dumps(states, indent=2) + "\n")
    return read_rows(out, manifest, suite)


def run_resolve(root, out, adb, stable_platform):
    _, hashes = checked_artifacts(root, "resolve")
    with (out / "resolve-unroot.txt").open("a", encoding="utf-8") as record:
        restart_adbd(adb, "unroot", record.write)
    before = stable_platform()
    adb("shell", "mkdir", REMOTE)
    adb("push", root / "resolve-probe", REMOTE + "/resolve-probe")
    adb("shell", "chmod", "755", REMOTE + "/resolve-probe")
    if adb("shell", "sha256sum", REMOTE + "/resolve-probe").split()[0] != hashes["resolve-probe"]:
        raise ValueError("Guest resolver differs from built ARM64 fixture")

    def look_up(name, keys, must_finish):
        """One process per library, see resolve.cc. The raw lines of all of them."""
        requests, remote = out / f"resolve-{name}-requests.txt", f"{REMOTE}/{name}.txt"
        requests.write_text(resolve.request_lines(keys))
        adb("push", requests, remote)
        if adb("shell", "sha256sum", remote).split()[0] != hashlib.sha256(requests.read_bytes()).hexdigest():
            raise ValueError("Guest resolver symbol list differs from the checked source inventory")
        text = ""
        for lib in resolve.LIBS:
            if not any(key.split(":")[1] == lib for key in keys):
                continue
            log = f"resolve-{name}-{lib}.txt"
            try:
                text += adb("shell", REMOTE + "/resolve-probe", remote, lib, timeout=180, log=log)
            except (ValueError, sp.SubprocessError) as error:
                if must_finish:
                    raise
                # What it printed before it stopped is still an answer.
                print(f"Candidate lookup stopped in {lib}: {error}", flush=True)
                if (out / log).is_file():
                    text += (out / log).read_text(errors="replace") + "\n"
        return text

    raw = look_up("required", resolve.selected(), True)
    (out / "resolve-values.txt").write_text(raw)
    waiting = resolve.candidates()
    if waiting:
        others = look_up("candidate", waiting, False)
        (out / "resolve-candidate-values.txt").write_text(others)
        report = resolve.candidate_report(others, waiting)
        (out / "resolve-candidates.tsv").write_text("".join(
            f"{key}\t{state}\t{json.dumps(actual, sort_keys=True)}\n" for key, (state, actual) in report.items()))
        print(resolve.candidate_summary(report), flush=True)
    if stable_platform() != before:
        raise ValueError("Platform restarted during actual symbol resolution")
    return resolve.parse(raw)
