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

    def test_full_run_waits_for_approval_on_pull_requests(self):
        text = (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
        job = re.search(r"^  approve-full:\n(.*?)(?=^  [\w-]+:\n)", text, re.M | re.S)
        self.assertIsNotNone(job)
        self.assertIn("name: ${{ github.event_name == 'pull_request' && 'full-ci' || 'full-ci-auto' }}", job.group(1))
        # Skipping this job in the merge queue would skip the jobs behind it.
        conditions = re.findall(r"^    if: (.*)$", job.group(1), re.M)
        self.assertEqual(conditions, ["needs.scripts.outputs.build == 'true'"])
        component = re.search(r"^  component:\n    needs: \[([^\]]+)\]\n    if: (.*)$", text, re.M)
        self.assertIsNotNone(component)
        self.assertIn("approve-full", component.group(1).split(", "))
        # An explicit status function here would let a rejected approval through.
        self.assertEqual(component.group(2), "needs.scripts.outputs.build == 'true'")


if __name__ == "__main__":
    unittest.main()
