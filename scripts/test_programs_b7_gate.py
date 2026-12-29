from importlib.util import module_from_spec, spec_from_file_location
from pathlib import Path
import json
import re
import unittest


ROOT = Path(__file__).resolve().parent.parent


def load(name):
    spec = spec_from_file_location(name, ROOT / "tests/programs" / (name + ".py"))
    mod = module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


CHECK = load("check")
ARGV0 = load("argv0_fixture")


class NextB7GateTest(unittest.TestCase):
    def test_program_matrix_matches_all_spec_categories(self):
        spec = json.loads((ROOT / "tests/programs/expectations.json").read_text())
        workflow = (ROOT / ".github/workflows/ci.yml").read_text()
        block = re.search(r"(?ms)^  programs:\n(.*?)(?=^  [a-z][\w-]*:\n|\Z)", workflow)
        self.assertIsNotNone(block)
        entries = re.findall(r"(?m)^\s+category: \[([^\]]+)\]\s*$", block.group(1))
        self.assertEqual(len(entries), 1)
        matrix = [value.strip() for value in entries[0].split(",")]
        self.assertEqual(len(matrix), len(set(matrix)))
        self.assertEqual(set(matrix), {case["category"] for case in spec["cases"].values()})

    def test_reset_disposition_requires_exact_owned_symbol(self):
        oracle = {"values": {"symbol:b7_wait_handler": 123}}
        self.assertEqual(CHECK.reset_action_class({"raw_handler": 0}, oracle), 0)
        self.assertEqual(CHECK.reset_action_class({"raw_handler": 123}, oracle), 1)
        self.assertEqual(CHECK.reset_action_class({"raw_handler": 124}, oracle), 2)
        with self.assertRaises((KeyError, ValueError)):
            CHECK.reset_action_class({"raw_handler": 123}, {"values": {}})

    def test_symlink_atime_requires_both_raw_fields_and_clock_bound(self):
        oracle = {"stat": {"b7-target": {"atime_sec": 16, "atime_nsec": 22}},
                  "values": {"realtime-before-ns": 30_000_000_100,
                             "realtime-after-ns": 30_000_000_200}}
        self.assertEqual(CHECK.symlink_atime_class({"sec": 16, "nsec": 22}, oracle), 0)
        self.assertEqual(CHECK.symlink_atime_class({"sec": 30, "nsec": 150}, oracle), 1)
        self.assertEqual(CHECK.symlink_atime_class({"sec": 30, "nsec": 99}, oracle), 2)
        self.assertEqual(CHECK.symlink_atime_class({"sec": 30, "nsec": 201}, oracle), 2)
        self.assertEqual(CHECK.symlink_atime_class({"sec": 29, "nsec": 150}, oracle), 2)
        self.assertEqual(CHECK.symlink_atime_class({"sec": 30, "nsec": 10**9}, oracle), 2)
        with self.assertRaises((KeyError, ValueError)):
            CHECK.symlink_atime_class({"sec": 30}, oracle)


    def test_expanded_sb_values_are_exact_and_complete(self):
        group = "litmus-sb-dmb-warmed"
        rows = [dict(group=group, nr=220, case=case, thread=0, round=512,
                     label=f"{group}/clone/{case}/t0/r512", expected=expected)
                for case, expected in ((200, {"one_of": [1, 4294967296, 4294967297]}),
                                       (202, 4294967297), (203, 0))]
        doc = {"records": rows, "ordered_sb_additional_rounds": {group: 16384}}
        actual = list(CHECK.spec_records(doc))
        self.assertEqual(len(actual), 3 * (16384 - 511))
        self.assertEqual(actual[:3], rows)
        self.assertEqual(actual[3]["round"], 513)
        self.assertEqual(actual[-3]["round"], 16384)
        self.assertEqual(actual[-3]["expected"], rows[0]["expected"])
        self.assertEqual(actual[-1]["label"], f"{group}/clone/203/t0/r16384")
        with self.assertRaises(ValueError):
            list(CHECK.spec_records(dict(doc, records=rows[:2])))

    def test_queue_zero_only_with_explicit_precall_proof(self):
        def valid(group, count, returns, evidence):
            rows = {56: count, 46: returns[count-1]}
            rows.update({57+i: value for i, value in enumerate(returns)})
            rows.update({60+i: value for i, value in enumerate(evidence)})
            return CHECK.kind7_operation_valid(
                group, {(group, 98, case, 0, 0): value for case, value in rows.items()})
        g = "futex-requeue"
        self.assertTrue(valid(g, 1, [1, -1000, -1000], [0, -1000, -1000]))
        self.assertTrue(valid(g, 3, [0, 0, 1], [1, 1, 0]))
        self.assertFalse(valid(g, 2, [0, 1, -1000], [0, 0, -1000]))
        self.assertFalse(valid(g, 3, [0, 0, 0], [1, 1, 1]))
        self.assertFalse(valid(g, 2, [-22, 1, -1000], [1, 0, -1000]))
        self.assertFalse(valid(g, 1, [1, 0, -1000], [0, 1, -1000]))
        self.assertFalse(valid("futex-wake-op-queued", 2, [0, 1, -1000], [1, 0, -1000]))

    def test_display_name_requires_complete_values_and_owned_image(self):
        name = "ordinary-worker"
        directory = "/tmp/owned-fixture"
        path = (directory + "/" + ARGV0.IMAGE).encode()
        words = name.encode().ljust(24, b"\x00")
        rows = [(172, 410, 123, 0, 0), (172, 411, 123, 0, 0),
                (78, 410, len(path), 0, 0), (221, 411, 2, 0, 0),
                (221, 412, len(name), 0, 0), (221, 413, 1, 0, 0)]
        rows += [(221, 414+i, int.from_bytes(words[i*8:(i+1)*8], "little"), 0, 0)
                 for i in range(3)]
        data = b"".join(ARGV0.ROW.pack(*row) for row in rows)
        stderr = b"B7_SELF_IMAGE=" + path + b"\n"
        self.assertTrue(ARGV0.checked(data, stderr, 53, directory, name)["passed"])
        self.assertFalse(ARGV0.checked(data[:-ARGV0.ROW.size], stderr, 53, directory, name)["passed"])
        self.assertFalse(ARGV0.checked(data, b"B7_SELF_IMAGE=/tmp/owned-fixture/display-name.txt\n",
                                      53, directory, name)["passed"])
        self.assertFalse(ARGV0.checked(data, stderr, 0, directory, name)["passed"])


    def test_exact_display_name_failure_receipt(self):
        for mode, cases in ARGV0.known_registry().items():
            for case, want in cases.items():
                with self.subTest(mode=mode, case=case):
                    directory = "/tmp/owned-fixture"
                    name = ARGV0.CASES[case]
                    raw = ARGV0.ROW.pack(172, 410, 123, 0, 0)
                    stderr = want["stderr"].replace("<CASE_DIR>", directory).encode()

                    def receipt(data, err, rc):
                        row = ARGV0.checked(data, err, rc, directory, name)
                        row["directory"] = directory
                        return ARGV0.adjudicate(mode, case, row, data, err)

                    ok = receipt(raw, stderr, want["exit"])
                    self.assertTrue(ok["known_wrong"])
                    self.assertFalse(ok["passed"])
                    self.assertFalse(receipt(raw, stderr + b"\n", want["exit"])["known_wrong"])
                    self.assertFalse(receipt(raw, b"", want["exit"])["known_wrong"])
                    self.assertFalse(receipt(raw + raw, stderr, want["exit"])["known_wrong"])
                    self.assertFalse(receipt(b"", stderr, want["exit"])["known_wrong"])
                    self.assertFalse(receipt(raw, stderr, 53)["known_wrong"])
                    if case == "text-name":
                        self.assertFalse(receipt(raw, stderr.replace(directory.encode(), b"/other"),
                                                 want["exit"])["known_wrong"])
                    ok["passed"] = True
                    self.assertFalse(ARGV0.adjudicate(mode, case, ok, raw, stderr)["known_wrong"])
                    if mode == "android":
                        row = {"status": "known wrong", "expected": ARGV0.expected(name),
                               "actual": ARGV0.failed_normalized(want["exit"]), "known_observed": want}
                        key = "program:exec-argv0-" + case
                        self.assertTrue(ARGV0.android_known_measurement(key, row))
                        self.assertFalse(ARGV0.android_known_measurement(key, dict(row, status="observed")))
                        self.assertFalse(ARGV0.android_known_measurement(key, dict(
                            row, actual=ARGV0.expected(name))))

if __name__ == "__main__":
    unittest.main()

