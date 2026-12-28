from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parent.parent


class MergeQueueTest(unittest.TestCase):
    def test_required_check_waits_for_every_job(self):
        # The merge queue requires only all-checks, so a job left out of its
        # needs could fail and still be merged.
        text = (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
        jobs = re.findall(r"^  ([\w-]+):\s*$", text.split("\njobs:\n", 1)[1], re.M)
        gate = re.search(r"^  all-checks:\n    needs: \[([^\]]+)\]$", text, re.M)
        self.assertIsNotNone(gate)
        needs = [name.strip() for name in gate.group(1).split(",")]
        self.assertEqual(sorted(needs), sorted(set(jobs) - {"all-checks"}))
        self.assertRegex(text.split("\njobs:\n", 1)[0], r"(?m)^  merge_group:$")


if __name__ == "__main__":
    unittest.main()
