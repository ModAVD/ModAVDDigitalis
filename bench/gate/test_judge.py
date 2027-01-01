"""python3 -I -B bench/gate/test_judge.py"""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

JUDGE = Path(__file__).with_name("judge.py")
WAIVER = "game/a\t{}\thttps://github.com/ModAVD/ModAVD/issues/1\treason\n"


class JudgeTest(unittest.TestCase):
    def judge(self, changes, again=0, waiver=None, workload="game/a", options=()):
        """changes: how much slower NEW is on each machine, in %."""
        with tempfile.TemporaryDirectory() as d:
            files = []
            for i, change in enumerate(changes):
                files.append(Path(d, f"{i}.jsonl"))
                row = {"k": workload, "t": {"base": 100, "again": 100 + again, "new": 100 + change}}
                files[-1].write_text((json.dumps(row) + "\n") * 3)
            if waiver is not None:
                Path(d, "waivers").write_text(waiver)
                options = (*options, "--waivers", Path(d, "waivers"))
            return subprocess.run([sys.executable, "-I", "-B", JUDGE, *files, *options], capture_output=True, text=True)

    def test_median_of_the_machines_decides(self):
        self.assertEqual(self.judge([1, 2, 12]).returncode, 0)
        self.assertEqual(self.judge([1, 6, 12]).returncode, 1)

    def test_missing_machine_and_noise_fail(self):
        self.assertEqual(self.judge([0, 0]).returncode, 1)
        self.assertEqual(self.judge([0, 0, 0], again=4).returncode, 1)

    def test_waiver_has_a_limit_and_needs_every_field(self):
        self.assertEqual(self.judge([8, 8, 8], waiver=WAIVER.format(10)).returncode, 0)
        self.assertEqual(self.judge([12, 12, 12], waiver=WAIVER.format(10)).returncode, 1)
        self.assertEqual(self.judge([0, 0, 0], waiver="game/a 10 because\n").returncode, 1)

    def test_only_reports(self):
        self.assertEqual(self.judge([20, 20, 20], workload="frame/cold-cache").returncode, 0)
        run = self.judge([20, 20, 20], options=["--report-only"])
        self.assertEqual(run.returncode, 0)
        self.assertIn("::warning::", run.stdout)


if __name__ == "__main__":
    unittest.main()
