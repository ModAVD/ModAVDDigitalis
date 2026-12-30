# SPDX-License-Identifier: Apache-2.0
"""Items that other cases of the same run establish. The list is derived.tsv."""
import json
from pathlib import Path
import re

HERE = Path(__file__).resolve().parent
PASSED = "passed"
# These two items stand for a whole suite. They hold when every case that is run holds.
AGGREGATES = {"apk": "app:ndk-tests-apk", "ndk": "program:ndk-program-tests-dynamic"}
GUEST = "d12-ndk"
HOST_REPORT = "host-test-reports/berberis_arm64_host_tests"


def rows(path=None):
    result = {}
    for line in (path or HERE / "derived.tsv").read_text().splitlines():
        if not line or line.startswith("#"):
            continue
        cols = line.split("\t")
        if len(cols) != 5:
            raise ValueError(f"Malformed derived item: {line}")
        key, suite, cases, call, reason = cols
        cases = cases.split(",")
        if (key in result or not key.startswith("forward:") or suite not in {"ndk", GUEST, "host"}
                or any(not re.fullmatch(r"\w+\.\w+", case) for case in cases) or len(set(cases)) != len(cases)
                or not re.fullmatch(r"\w+|-", call) or not reason.strip()):
            raise ValueError(f"Malformed or duplicate derived item: {line}")
        result[key] = {"suite": suite, "cases": cases, "call": call}
    return result


def keys():
    return set(rows()) | set(AGGREGATES.values())


def verify_sources(bt, listed=None):
    """Each named case still exists, and its file still calls the function."""
    roots = {"ndk": bt / "tests/ndk_program_tests", "host": bt / "android_api/digitalis_extra_proxy",
             GUEST: HERE / "upstream/d12_bionic.cc"}
    texts = {suite: [re.sub(r"/\*.*?\*/|//[^\n]*", "", path.read_text(), flags=re.S)
                     for path in sorted(root.rglob("*.cc") if root.is_dir() else [root])] for suite, root in roots.items()}
    listed = rows() if listed is None else listed
    verify_registered(roots["host"], listed)
    for key, row in listed.items():
        for case in row["cases"]:
            group, name = case.split(".")
            found = [text for text in texts[row["suite"]]
                     if re.search(rf"\bTEST(?:_F)?\(\s*{group}\s*,\s*{name}\s*\)", text)]
            if len(found) != 1:
                raise ValueError(f"{key}: expected one source file for {case}, found {len(found)}")
            text, called = found[0], rf"\b{row['call']}\s*\("
            if row["suite"] == GUEST:
                # All of them are in one file, so look at this case alone. It gets two functions by name, with dlsym.
                text = re.split(rf"\bTEST\(\s*{group}\s*,\s*{name}\s*\)", text)[1].split("\nTEST(")[0]
                called += rf'|"{row["call"]}"'
            if row["call"] != "-" and not re.search(called, text):
                raise ValueError(f"{key}: {case} no longer calls {row['call']}")


def verify_registered(directory, listed):
    """A unit test calls its stub directly. The product must register this stub for the library and name of the item."""
    from coverage import array, cpp_text, rows as table_rows
    tables = {}
    for path in sorted(directory.glob("digitalis_extra_*_trampolines.cc")):
        text = cpp_text(path)
        for lib, name in re.findall(r'\bREGISTER_DIGITALIS_EXTRA_TRAMPOLINES\(\s*"([^"]+)\.so"\s*,\s*(\w+)\s*\)', text):
            tables.setdefault(lib, []).append(table_rows(array(text, "KnownTrampoline", name), path))
    for key, row in listed.items():
        if row["suite"] == "host":
            _, lib, symbol = key.split(":")
            found = [table[symbol] for table in tables.get(lib, []) if symbol in table]
            if found != [row["call"]]:
                raise ValueError(f"{key}: the extra table of {lib} has {found}, not {row['call']}")


def host_result(report, case):
    """PASSED only for one clean result of this unit test in a finished, successful report."""
    try:
        text = report.with_suffix(".txt").read_text(errors="replace")
        code = report.with_suffix(".exit").read_text().strip()
    except OSError as error:
        return f"no host test report: {error}"
    if code != "0":
        return f"host tests exit {code}"
    ends = re.findall(rf"^\[ +(OK|FAILED|SKIPPED) +\] {re.escape(case)} \(\d+ ms\)$", text, re.M)
    return PASSED if ends == ["OK"] else f"results: {ends}"


def receipts(directory, image, results, failed_platform, wanted):
    """One ordinary receipt per item, recomputed from the receipts of the cases it stands on."""
    from upstream import check

    def upstream(suite, case):
        key = f"d12:ndk:{case}" if suite == GUEST else check.case_key(suite, case)
        row = results.get(key)
        if row is None or key in failed_platform or row["status"] != "observed":
            return f"not measured: {row['status'] if row else 'no receipt'}"
        return row["actual"]

    listed = rows()
    for key in sorted(wanted):
        if key in listed:
            suite, cases = listed[key]["suite"], listed[key]["cases"]
        else:
            suite = next(name for name, item in AGGREGATES.items() if item == key)
            manifest = json.loads(
                (directory / f"android-{image}-upstream-{suite}" / "upstream-manifest.json").read_text())
            cases = check.active_names(manifest, suite)
        if suite == "host":
            expected = {case: PASSED for case in cases}
            actual = {case: host_result(directory / HOST_REPORT, case) for case in cases}
        else:
            expected = {case: {"case": case, "gtest": "passed"} for case in cases}
            actual = {case: upstream(suite, case) for case in cases}
        yield {"entry": key, "expected": expected, "actual": actual, "status": "observed"}
