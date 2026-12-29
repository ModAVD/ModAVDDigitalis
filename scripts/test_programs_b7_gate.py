from importlib.util import module_from_spec, spec_from_file_location
from pathlib import Path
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


if __name__ == "__main__":
    unittest.main()

