#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Inventory exactly the pinned upstream ARM64 source inputs for the NDK suites."""
import argparse
import hashlib
import json
from pathlib import Path
import re

# The upstream Android.bp declares this common filegroup, lib64 clone3,
# ARM64 common and dynamic-only CPU features, and dynamic-only tests.
# Parse the filegroup itself so added/deleted common source is not missed.
APK_CC = ("jni/shared_library_test.cc", "jni/user_apk_test.cc", "jni/jni_test.cc", "jni/jni_test_main.cc")
ARM64 = ("arm64/handle_not_executable_test.cc", "arm64/runtime_code_patching_test.cc",
         "arm64/sigill_test.cc", "arm64/setjmp_test.cc", "arm64/cpu_features_test.cc")
DYNAMIC = ("clone3_test.cc", "signal_stress_test.cc", "system_properties_test.cc")


def comments(text):
    return re.sub(r"/\*.*?\*/|//[^\n]*", "", text, flags=re.S)


def ndk_sources(root):
    bp = comments((root / "ndk_program_tests/Android.bp").read_text())
    matches = re.findall(r'filegroup\s*\{\s*name:\s*"berberis_ndk_program_tests_srcs",\s*srcs:\s*\[(.*?)\]', bp, re.S)
    if len(matches) != 1:
        raise ValueError("Upstream common NDK source group changed")
    common = tuple(re.findall(r'"([^"]+\.cc)"', matches[0]))
    sources = common + ARM64 + DYNAMIC
    if len(set(sources)) != len(sources) or any(not (root / "ndk_program_tests" / f).is_file() for f in sources):
        raise ValueError("Duplicate or missing upstream ARM64 source")
    for path in ARM64 + DYNAMIC:
        if f'"{path}"' not in bp:
            raise ValueError(f"Upstream Android.bp no longer selects {path}")
    return sources


def gtest_cases(root, sources):
    items = []
    for path in sources:
        text = comments((root / path).read_text())
        items.extend(f"{suite}.{case}" for suite, case in re.findall(
            r'\bTEST(?:_F)?\(\s*(\w+)\s*,\s*(\w+)\s*\)', text))
    if not items or len(set(items)) != len(items):
        raise ValueError(f"Empty/duplicate gtest source inventory: {root.name}")
    return sorted(items)


def case_inventory(root):
    ndk = ndk_sources(root)
    java = root / "jni_tests/src/com/berberis/jnitests/JniTests.java"
    jni = sorted(re.findall(r'@Test\s+public\s+void\s+(\w+)\s*\(', comments(java.read_text())))
    if not jni or len(set(jni)) != len(jni):
        raise ValueError("Invalid upstream JNI case inventory")
    return {"jni": jni, "apk": gtest_cases(root / "tests_apk", APK_CC),
            "ndk": gtest_cases(root / "ndk_program_tests", ndk)}


def case_key(suite, case):
    return f"upstream-case:{suite}:{case}"


def manifest(root, out):
    ndk = ndk_sources(root)
    java = root / "jni_tests/src/com/berberis/jnitests/JniTests.java"
    items = case_inventory(root)
    source_files = [root / "ndk_program_tests" / p for p in ndk]
    source_files += [root / "tests_apk" / p for p in APK_CC]
    source_files += [java, root / "jni_tests/jni/jni_tests.cc",
                     root / "tests_apk/jni/shared_lib.cc"]
    out.write_text(json.dumps({"cases": items, "ndk_sources": ndk,
                               "sources": {str(p.relative_to(root)): hashlib.sha256(p.read_bytes()).hexdigest()
                                           for p in source_files}}, indent=2) + "\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tests", type=Path)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    manifest(args.tests, args.out)
