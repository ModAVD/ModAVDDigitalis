# SPDX-License-Identifier: Apache-2.0
"""Synthetic ordinary receipt controls only; no guest execution."""
from importlib.util import module_from_spec, spec_from_file_location
import json
from pathlib import Path
import tempfile
import unittest


HERE = Path(__file__).resolve().parent
spec = spec_from_file_location("ordinary_names", HERE / "argv0_fixture.py")
NAMES = module_from_spec(spec)
spec.loader.exec_module(NAMES)


def native_values(name, directory):
    path = (directory + "/" + NAMES.IMAGE).encode()
    words = name.encode().ljust(24, b"\x00")
    rows = [(172, 410, 123, 0, 0), (172, 411, 123, 0, 0),
            (78, 410, len(path), 0, 0), (221, 411, 2, 0, 0),
            (221, 412, len(name), 0, 0), (221, 413, 1, 0, 0)]
    rows.extend((221, 414 + i, int.from_bytes(words[i*8:(i+1)*8], "little"), 0, 0)
                for i in range(3))
    return b"".join(NAMES.ROW.pack(*row) for row in rows), b"B7_SELF_IMAGE=" + path + b"\n"


class OrdinaryReceiptCoverage(unittest.TestCase):
    def make_reports(self, root):
        modes = NAMES.LINUX_MODES
        for mode in modes:
            base = root / f"programs-report-{mode}-syscalls"
            ref = base / "reference/argv0"
            actual = base / "argv0-actual"
            ref.mkdir(parents=True)
            actual.mkdir()
            native_report = {"mode": "native", "probe_sha256": "a" * 64, "cases": {}}
            actual_report = {"mode": mode, "probe_sha256": "a" * 64, "cases": {}}
            for case, name in NAMES.CASES.items():
                directory = "/tmp/ordinary-native-receipt"
                raw, err = native_values(name, directory)
                nr = NAMES.retain(ref, case, raw, err, 53, directory, name)
                self.assertTrue(nr["passed"])
                native_report["cases"][case] = nr
                directory = "/tmp/ordinary-actual-receipt"
                raw, err = native_values(name, directory)
                ar = NAMES.retain(actual, case, raw, err, 53, directory, name)
                self.assertTrue(ar["passed"])
                actual_report["cases"][case] = ar
            NAMES.save(ref / "results.json", native_report)
            NAMES.save(actual / "results.json", actual_report)
        return modes

    def test_correct_names_count_in_every_mode(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            modes = self.make_reports(root)
            result, errors = NAMES.linux_coverage_receipts(root, set(modes))
            self.assertEqual(errors, [])
            self.assertEqual(set(result), set(NAMES.LINUX_COVERAGE.values()))
            self.assertTrue(all(value == ["value checked"] * 4
                                for value in result.values()))
            self.assertNotIn("syscall/execve/argv0-distinct-executable-name", result)
            self.assertNotIn("syscall/execve/argv0-proc-self-exe-identity", result)

    def test_changed_one_raw_result_is_red_without_losing_other_results(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            modes = self.make_reports(root)
            base = root / f"programs-report-{modes[0]}-syscalls" / "argv0-actual"
            # Mutate only synthetic receipt bytes, never execute a guest. The
            # last record has the last part of the name.
            raw = bytearray((base / "label.bin").read_bytes())
            raw[-NAMES.ROW.size + 8] ^= 1
            (base / "label.bin").write_bytes(raw)
            result, errors = NAMES.linux_coverage_receipts(root, set(modes))
            self.assertTrue(errors)
            self.assertEqual(result[NAMES.LINUX_COVERAGE["label"]][1], "failed")
            self.assertEqual(result[NAMES.LINUX_COVERAGE["basename"]][1], "value checked")
            self.assertEqual(result[NAMES.LINUX_COVERAGE["label"]][2:], ["value checked", "value checked"])

    def test_failed_start_is_red_even_if_its_report_says_so(self):
        # What the runner did when it looked for the program under its argv[0].
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            modes = self.make_reports(root)
            base = root / f"programs-report-{modes[0]}-syscalls" / "argv0-actual"
            report = json.loads((base / "results.json").read_text())
            row = NAMES.retain(base, "label", NAMES.ROW.pack(172, 410, 456, 0, 0),
                               b"Unable to get realpath of ordinary-worker\n", 125,
                               "/tmp/ordinary-actual-receipt", NAMES.CASES["label"])
            self.assertFalse(row["passed"])
            row["errors"].append("different from independent ARM native receipt")
            report["cases"]["label"] = row
            NAMES.save(base / "results.json", report)
            result, errors = NAMES.linux_coverage_receipts(root, set(modes))
            self.assertEqual(len(errors), 1)
            self.assertEqual(result[NAMES.LINUX_COVERAGE["label"]][1], "failed")

    def test_missing_shard_does_not_infer_its_results(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            modes = self.make_reports(root)
            result, errors = NAMES.linux_coverage_receipts(root, set(modes[1:]))
            self.assertEqual(errors, [])
            self.assertTrue(all(value == ["value checked", "not run", "value checked", "value checked"]
                                for value in result.values()))

    def test_signal_round_and_new_labels_are_explicit(self):
        doc = json.loads((HERE / "expectations.json").read_text())
        rows = [r for r in doc["records"] if r["group"] == "b8-signal-computation"]
        self.assertEqual(len(rows), 908)
        for rnd in range(1, 101):
            observed = [r for r in rows if r["round"] == rnd]
            self.assertEqual(len(observed), 9)
            self.assertEqual(len({r["label"] for r in observed}), 9)
            values = {r["case"]: r["expected"] for r in observed
                      if r["syscall"] == "rt_sigaction"}
            self.assertEqual(values[701], 10)
            self.assertEqual(values[702], rnd)
            self.assertEqual(values[703], (rnd - 1) % 5 + 1)
            self.assertEqual(values[705], (131328, 8512, 512, 256, 128)[(rnd - 1) % 5])


if __name__ == "__main__":
    unittest.main()
