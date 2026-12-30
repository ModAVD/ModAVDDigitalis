# SPDX-License-Identifier: Apache-2.0
"""Checks of the last program cases and their lists on made-up receipts. Runs no guest."""
from importlib.util import module_from_spec, spec_from_file_location
import json
from pathlib import Path
import shutil
import tempfile
import unittest
from unittest import mock
import zlib


ROOT = Path(__file__).resolve().parent.parent
PROGRAMS = ROOT / "tests/programs"


def load(name):
    spec = spec_from_file_location("last_test_" + name, PROGRAMS / (name + ".py"))
    module = module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


CHECK, ELSEWHERE, WHOLE, INVENTORY = map(load, ("check", "elsewhere", "upstream_programs", "d13_inventory"))
SPEC = json.loads((PROGRAMS / "expectations.json").read_text(encoding="utf-8"))


class Scratch(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)


class CaseTest(unittest.TestCase):
    def test_every_case_has_a_control_that_its_criterion_refuses(self):
        controls = CHECK.d13_module().CONTROLS
        cases = {name for name in SPEC["cases"] if name.startswith("last-")}
        self.assertEqual(cases, {name for name in controls if name.startswith("last-")})
        rows = {(row["group"], row["nr"], row["case"]): row["expected"] for row in SPEC["records"]
                if row["group"] in cases}
        for name in sorted(cases):
            nr, case, _, _, bad = controls[name]
            with self.subTest(case=name):
                expected = rows[name, nr, case]
                # The number of processors of the machine is the only one that is not fixed.
                if name != "last-cpuinfo":
                    self.assertIs(type(expected), int)
                    self.assertFalse(CHECK.matches(bad, expected))

    def test_cases_that_can_end_early_have_one_record(self):
        # Only then can a crash be registered by its exact place.
        crashed = set()
        for line in (PROGRAMS / "known-failures.txt").read_text(encoding="utf-8").splitlines():
            if line.startswith("last-") and line.split()[3].startswith(("exit:", "guest-signal:")):
                crashed.add(line.split("/")[0])
        self.assertGreater(len(crashed), 5)
        for name in crashed:
            self.assertEqual(sum(row["group"] == name for row in SPEC["records"]), 1, name)


class ListTest(Scratch):
    def test_lists_fit_together(self):
        pending = CHECK.read_names(PROGRAMS / "not-yet-tested.txt")
        candidates = CHECK.read_names(PROGRAMS / "candidates.txt")
        catalog = json.loads((PROGRAMS / "syscall-subitems.json").read_text(encoding="utf-8"))
        items = {item for children in catalog.values() for item in children}
        items |= CHECK.read_names(PROGRAMS / "features.txt")
        scheduled = {item for case in SPEC["cases"].values() for item in case["covers"]}
        outside = ELSEWHERE.rows(PROGRAMS / "elsewhere.tsv").keys(), WHOLE.item_results().keys()
        self.assertFalse(outside[0] & outside[1])
        for listed in outside:
            self.assertLessEqual(listed, items)
            self.assertFalse(listed & scheduled)
            scheduled |= listed
        self.assertEqual(INVENTORY.candidate_errors(candidates, pending, scheduled), [])
        self.assertFalse(pending & INVENTORY.reasons(PROGRAMS / "out-of-scope.tsv").keys())

    def test_candidates_have_a_test_and_are_pending(self):
        def errors(candidates, pending=frozenset("ab"), scheduled=frozenset("ab")):
            return INVENTORY.candidate_errors(set(candidates), set(pending), set(scheduled))
        self.assertEqual(errors("ab"), [])
        self.assertIn("not pending: ['c']", errors("abc", scheduled="abc")[0])
        self.assertIn("without any test: ['b']", errors("ab", scheduled="a")[0])
        self.assertIn("not candidates: ['b']", errors("a")[0])

    def test_a_measured_candidate_may_wait_and_nothing_else(self):
        (self.root / "excluded.tsv").write_text("x\treason\n")
        (self.root / "forms.tsv").write_text("")

        def errors(measured, pending, ready=()):
            return INVENTORY.reconciled(self.root / "excluded.tsv", self.root / "forms.tsv", set("abx"),
                                        set(measured), set(pending), set(ready))[1]
        self.assertEqual(errors("a", "b"), [])
        self.assertEqual(errors("a", "ab", "a"), [])
        self.assertEqual(len(errors("a", "ab")), 1)
        self.assertEqual(len(errors("", "b")), 1)


class ElsewhereTest(Scratch):
    def repository(self, assertion="EXPECT_EQ(1, 1);", extra=""):
        def write(path, text):
            (self.root / path).parent.mkdir(parents=True, exist_ok=True)
            (self.root / path).write_text(text)
        write("src/one_test.cc", f"TEST(One, Good) {{\n  {assertion}\n}}\nTEST(One, Other) {{\n  EXPECT_EQ(2, 2);\n}}\n")
        write("src/binary_translation/tests/ndk_program_tests/two_test.cc", "TEST(Two, Case) {}\n" + extra)
        write("tests/android/checked.txt", "upstream-case:ndk:Two.Case\n")
        write("tests/android/upstream/deferred.tsv", "# entry\nupstream-case:ndk:Two.Later\treason\n")
        write("reports/host-test-reports/berberis_arm64_host_tests.txt", "[       OK ] One.Good (0 ms)\n")
        write("reports/host-test-reports/berberis_arm64_host_tests.exit", "0\n")

    def result(self, *row):
        (self.root / "list.tsv").write_text("\t".join(row) + "\n")
        (_, state), = ELSEWHERE.results(self.root / "reports", ELSEWHERE.rows(self.root / "list.tsv"), self.root).items()
        return state

    def test_unit_test_counts_only_with_its_result_and_its_assertion(self):
        row = ("item", "host", "One.Good", "src/one_test.cc", "EXPECT_EQ(1, 1);", "reason")
        report = self.root / "reports/host-test-reports/berberis_arm64_host_tests.txt"
        self.repository()
        self.assertEqual(self.result(*row), "passed")
        self.assertIn("no longer has", self.result(*row[:4], "EXPECT_EQ(2, 2);", "reason"))  # of the next test
        for text in ("[  FAILED  ] One.Good (0 ms)\n", "", 2 * "[       OK ] One.Good (0 ms)\n"):
            report.write_text(text)
            self.assertNotEqual(self.result(*row), "passed")
        self.repository()
        report.with_suffix(".exit").write_text("1\n")
        self.assertNotEqual(self.result(*row), "passed")

    def test_android_item_has_to_be_registered_there(self):
        source = "src/binary_translation/tests/ndk_program_tests/two_test.cc"
        row = ("upstream/tests/ndk_program_tests/two_test.cc", "android", "upstream-case:ndk:Two.Case", source,
               "TEST(Two, Case)", "reason")
        self.repository()
        self.assertEqual(self.result(*row), "passed")
        self.repository(extra="TEST(Two, Later) {}\n")
        self.assertEqual(self.result(*row), "passed")
        self.repository(extra="TEST(Two, New) {}\n")
        self.assertIn("Two.New", self.result(*row))
        self.repository()
        (self.root / "tests/android/checked.txt").write_text("another\n")
        self.assertIn("not in tests/android/checked.txt", self.result(*row))


class WholeProgramTest(Scratch):
    PLAN = {"ndk_program_tests": ["A.One", "A.Two"], "inline_asm_tests": ["I.Good"]}

    @staticmethod
    def xml(case, failure=None):
        group, name = case.split(".")
        inner = f'<failure message="{failure}" type=""/>' if failure else ""
        return f'<testsuites><testsuite><testcase name="{name}" status="run" result="completed" classname="{group}">{inner}</testcase></testsuite></testsuites>'

    def side(self, mode, change=None, final="0x1234"):
        out = self.root / f"programs-whole-{mode}"
        shutil.rmtree(out, ignore_errors=True)
        out.mkdir()
        exits = {}

        def gtest(program, case, name=None, code=0, failure=None):
            (out / f"{program}.{name or case}.xml").write_text(self.xml(case, failure))
            exits[f"{program}.{name or case}"] = code
        gtest("ndk_program_tests", "A.One")
        gtest("ndk_program_tests", "A.Two")
        gtest("inline_asm_tests", "I.Good", "all")
        gtest("ndk_program_tests", WHOLE.CONTROL, code=1, failure=(
            "/home/x/upstream_support.cc:31&#x0A;Expected equality of these values:&#x0A;  got&#x0A;    Which is: 86"
            "&#x0A;  0x57&#x0A;    Which is: 87"))
        for job, seed in (("coremark", "0xe9f5"), ("coremark-control", "0x18f2")):
            fields = dict(WHOLE.CHECKSUMS, seedcrc=seed, Iterations=str(WHOLE.ITERATIONS), **{"[0]crcfinal": final})
            (out / (job + ".out")).write_text("".join(f"{key:<17}: {value}\n" for key, value in fields.items()))
            exits[job] = 0
        plain = WHOLE.zlib_input()
        for job, (argument, data) in WHOLE.zlib_jobs().items():
            got = plain if argument == "d" else zlib.compress(plain, int(argument))
            (out / (job + ".in")).write_bytes(data)
            (out / (job + ".out")).write_bytes(got)
            (out / (job + ".err")).write_text(f"crc32={zlib.crc32(plain):08x} adler32={zlib.adler32(plain):08x} "
                                              f"in={len(data)} out={len(got)}\n")
            exits[job] = 3 if job.endswith("-control") else 0
        if change:
            change(out, exits)
        (out / "receipts.json").write_text(json.dumps({"mode": mode, "programs": {"p": "1"}, "exits": exits}))
        return out

    def coverage(self, change=None, known="", **options):
        here = self.root / "lists"
        here.mkdir(exist_ok=True)
        (here / "upstream-known.tsv").write_text(known)
        items = {"one": ["ndk_program_tests.A.One"], "all": ["ndk_program_tests.A.One", "ndk_program_tests.A.Two"],
                 "asm": ["inline_asm_tests.I.Good"], "mark": ["coremark"], "zlib": ["zlib.decompress"]}
        for mode in WHOLE.SIDES:
            self.side(mode, change if mode == "two-gear" else None, **(options if mode == "two-gear" else {}))
        with mock.patch.object(WHOLE, "plan", lambda: self.PLAN), mock.patch.object(WHOLE, "item_results", lambda: items):
            return WHOLE.coverage(self.root, here)

    def test_complete_reports(self):
        found, errors = self.coverage()
        self.assertEqual(errors, [])
        self.assertEqual(set(map(tuple, found.values())), {("value checked",) * 4})

    def test_one_wrong_test_fails_its_items_only(self):
        def crash(out, exits):
            (out / "ndk_program_tests.A.Two.xml").unlink()
            exits["ndk_program_tests.A.Two"] = -11
        found, errors = self.coverage(crash)
        self.assertEqual(errors, ["whole programs, two-gear ndk_program_tests.A.Two: signal 11"])
        self.assertEqual(found["all"], ["value checked"] * 3 + ["failed"])
        self.assertEqual(found["one"], ["value checked"] * 4)
        row = "two-gear\tndk_program_tests.A.Two\tsignal 11\treason\n"
        found, errors = self.coverage(crash, row)
        self.assertEqual((errors, found["all"][3]), ([], "known wrong"))
        # Another result, or the right one, is not the known one.
        self.assertEqual(len(self.coverage(crash, row.replace("11", "6"))[1]), 2)
        self.assertEqual(len(self.coverage(None, row)[1]), 1)

    def test_physical_arm_is_right_where_the_test_is_not(self):
        def fail(out, exits):
            (out / "ndk_program_tests.A.Two.xml").write_text(self.xml("A.Two", "t.cc:1&#x0A;other value"))
            exits["ndk_program_tests.A.Two"] = 1
        native = "native\tndk_program_tests.A.Two\tfailed: other value\treason\n"
        mode = "{}\tndk_program_tests.A.Two\tpassed\treason\n".format

        def run(sides, known):
            real = self.side
            with mock.patch.object(self, "side", lambda name, *_, **__: real(name, fail if name in sides else None)):
                found, errors = self.coverage(known=known)
            return found["all"], errors
        self.assertEqual(run(WHOLE.SIDES, native), (["value checked"] * 4, []))
        self.assertEqual(run(["native"], native + "".join(map(mode, WHOLE.MODES))),
                         (["value checked"] + ["known wrong"] * 3, []))
        self.assertEqual(len(run(["native"], native)[1]), 3)
        self.assertEqual(len(run(WHOLE.SIDES, "")[1]), 4)
        with self.assertRaisesRegex(ValueError, "the right result is no error"):
            run(WHOLE.SIDES, mode("two-gear"))

    def test_a_program_that_ended_early_is_read_case_by_case(self):
        def early(out, exits):
            (out / "inline_asm_tests.all.xml").unlink()
            exits["inline_asm_tests.all"] = -11
        self.assertEqual(self.coverage(early)[0]["asm"][3], "failed")

        def again(out, exits):
            early(out, exits)
            (out / "inline_asm_tests.I.Good.xml").write_text(self.xml("I.Good"))
            exits["inline_asm_tests.I.Good"] = 0
        self.assertEqual(self.coverage(again)[1], [])

    def test_other_checksums_and_other_data_are_wrong(self):
        self.assertIn("0x1234", self.coverage(final="0x9999")[1][0])

        def data(out, exits):
            (out / "decompress.out").write_bytes(b"x" + (out / "decompress.out").read_bytes()[1:])
        self.assertEqual(self.coverage(data)[1], ["whole programs, two-gear zlib.decompress: other data"])

    def test_a_control_that_is_not_refused_is_an_error(self):
        def passed(out, exits):
            (out / f"ndk_program_tests.{WHOLE.CONTROL}.xml").write_text(self.xml(WHOLE.CONTROL))
            exits[f"ndk_program_tests.{WHOLE.CONTROL}"] = 0
        self.assertIn("control.test: not refused", self.coverage(passed)[1][0])

        def damaged(out, exits):
            exits["decompress-control"] = 0
        self.assertIn("control.zlib: not refused", self.coverage(damaged)[1][0])

    def test_missing_report(self):
        self.coverage()
        shutil.rmtree(self.root / "programs-whole-native")
        with mock.patch.object(WHOLE, "plan", lambda: self.PLAN), \
             mock.patch.object(WHOLE, "item_results", lambda: {"one": ["ndk_program_tests.A.One"]}):
            found, errors = WHOLE.coverage(self.root, self.root / "lists")
        self.assertEqual(found["one"][0], "not run")
        self.assertTrue(errors)

    def test_real_sources(self):
        plan = WHOLE.plan()
        self.assertGreater(len(plan["inline_asm_tests"]), 800)
        self.assertGreater(len(plan["ndk_program_tests"]), 100)
        listed = {line for line in (PROGRAMS / "features.txt").read_text(encoding="utf-8").splitlines()
                  if line.startswith(("real/", "target/", "upstream/"))}
        self.assertEqual(listed, WHOLE.item_results().keys()
                         | {item for item in ELSEWHERE.rows(PROGRAMS / "elsewhere.tsv") if item.startswith("upstream/")})


if __name__ == "__main__":
    unittest.main()