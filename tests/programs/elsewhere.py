# SPDX-License-Identifier: Apache-2.0
"""Items that a test outside this suite establishes. The list is elsewhere.tsv.

host: a unit test of the component job. Its report from the same run is read here.
android: an item of tests/android/checked.txt. The Android summary of the same run
measures each of those again, and all-checks needs both summaries.
In both cases the assertion named in the list still has to be in that test. For a
GoogleTest case that means between its own braces, and not in a comment.
"""
from pathlib import Path
import re

HERE = Path(__file__).resolve().parent
PASSED = "passed"
HOST_REPORT = "host-test-reports/berberis_arm64_host_tests"
KINDS = ("host", "android")


def rows(path):
    result = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        if not line or line.startswith("#"):
            continue
        cols = line.split("\t")
        if (len(cols) != 6 or cols[1] not in KINDS or not all(col.strip() == col and col for col in cols)
                or cols[0] in result):
            raise ValueError(f"{path.name}: malformed or duplicate row: {line}")
        item, kind, cases, source, assertion, reason = cols
        cases = cases.split(",")
        if kind == "host" and (len(cases) != 1 or not re.fullmatch(r"\w+\.\w+", cases[0])):
            raise ValueError(f"{path.name}: not a unit test: {cases}")
        result[item] = {"kind": kind, "cases": cases, "source": source, "assertion": assertion, "reason": reason}
    return result


def without_comments(text):
    return re.sub(r"/\*.*?\*/|//[^\n]*", "", text, flags=re.S)


def test_body(text, case):
    """What is between the braces of one test. Its last one is the first at the start of a line."""
    group, name = case.split(".")
    bodies = re.findall(rf"^TEST(?:_F)?\(\s*{group}\s*,\s*{name}\s*\)\s*\{{(.*?)^\}}", text, re.M | re.S)
    if len(bodies) != 1:
        raise ValueError(f"{case} is there {len(bodies)} times")
    return bodies[0]


def flat(text):
    return re.sub(r"\s+", " ", text)


def assertion_problem(row, repository):
    try:
        text = without_comments((repository / row["source"]).read_text(encoding="utf-8"))
        # Android items without such a name are programs and app cases with a source of their own.
        tests = [case.split(":")[-1] for case in row["cases"] if re.search(r"(^|:ndk:)\w+\.\w+$", case)]
        places = [test_body(text, case) for case in tests] or [text]
    except (OSError, ValueError) as error:
        return str(error)
    if any(flat(row["assertion"]) in flat(place) for place in places):
        return None
    return f"{' and '.join(tests) or row['source']} no longer has {row['assertion']!r}"


def host_result(report, case):
    """PASSED only for one clean result in a report that ended well."""
    try:
        text = report.with_suffix(".txt").read_text(errors="replace")
        code = report.with_suffix(".exit").read_text().strip()
    except OSError as error:
        return f"no host test report: {error}"
    if code != "0":
        return f"the host tests ended with {code}"
    ends = re.findall(rf"^\[ +(OK|FAILED|SKIPPED) +\] {re.escape(case)} \(\d+ ms\)$", text, re.M)
    return PASSED if ends == ["OK"] else f"results of {case}: {ends}"


def names(path):
    return {line for line in path.read_text(encoding="utf-8").splitlines() if line and not line.startswith("#")}


def file_problem(item, row, repository):
    """An item that stands for a whole upstream file needs every test in it."""
    if not item.startswith("upstream/"):
        return None
    source = repository / "src/binary_translation" / item.removeprefix("upstream/")
    if source != repository / row["source"]:
        return f"{row['source']} is not the file of this item"
    text = without_comments(source.read_text(encoding="utf-8"))
    there = {f"upstream-case:ndk:{group}.{name}" for group, name in
             re.findall(r"\bTEST(?:_F)?\(\s*(\w+)\s*,\s*(\w+)\s*\)", text)}
    deferred = {line.split("\t")[0] for line in names(repository / "tests/android/upstream/deferred.tsv")}
    missing = there - deferred - set(row["cases"])
    return f"tests of the file that nobody names: {sorted(missing)}" if missing or not there else None


def results(reports, listed=None, repository=None):
    """item -> PASSED, or why this run does not establish it."""
    listed = rows(HERE / "elsewhere.tsv") if listed is None else listed
    repository = repository or HERE.parents[1]
    android = repository / "tests/android"
    checked = names(android / "checked.txt") if any(row["kind"] == "android" for row in listed.values()) else set()
    found = {}
    for item, row in listed.items():
        problem = assertion_problem(row, repository) or file_problem(item, row, repository)
        if problem is None and row["kind"] == "host":
            problem = host_result(reports / HOST_REPORT, row["cases"][0])
            problem = None if problem == PASSED else problem
        elif problem is None and set(row["cases"]) - checked:
            problem = f"not in tests/android/checked.txt: {sorted(set(row['cases']) - checked)}"
        found[item] = PASSED if problem is None else problem
    return found