import os
from pathlib import Path
import re
import subprocess
import tempfile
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

    def test_component_builds_for_source_changes(self):
        text = (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
        pattern = re.search(r"""grep -qE '([^']+)' <<< "\$files" \|\| build=false""", text)
        self.assertIsNotNone(pattern)
        for path in ("src/binary_translation/Android.bp", "src/native_bridge_support/file.cc"):
            self.assertRegex(path, pattern[1])
        self.assertNotRegex("docs/changes.md", pattern[1])

    def test_component_failure_skips_dependent_summaries(self):
        # A failed build leaves no inventory or results, so running a summary
        # would report a second, misleading failure.
        text = (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
        body = text.split("\njobs:\n", 1)[1]
        checked = 0
        for name, job in re.findall(r"^  ([\w-]+):\n(.*?)(?=^  [\w-]+:\n|\Z)", body, re.M | re.S):
            needs = re.search(r"^    needs: \[([^\]]+)\]$", job, re.M)
            condition = re.search(r"^    if: (.*always\(\).*)$", job, re.M)
            if name == "all-checks" or not needs or not condition:
                continue
            if "component" in needs[1].split(", ") and "signal_stress" not in condition[1]:
                checked += 1
                with self.subTest(job=name):
                    self.assertIn("needs.component.result == 'success'", condition[1])
        self.assertGreaterEqual(checked, 3)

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


class DownloadRetryTest(unittest.TestCase):
    SCRIPT = ROOT / ".github/retry-download.sh"

    def test_only_downloads_are_tried_again(self):
        allowed = re.compile(r'''git -C "\$(?:RUNNER_TEMP/packaging|work/coremark)" fetch |sdkmanager --install '''
                             r'''|bash -c 'sdkmanager --list >"\$1"' |sudo apt-get (?:update|install) ''')
        needs_it = re.compile(r"\bapt-get |\bsdkmanager --(?:install|list) |fetch -q --depth 1 ")
        found = 0
        for folder in (".github", "tests"):
            for path in sorted((ROOT / folder).rglob("*")):
                if path.suffix not in (".yml", ".sh") or path == self.SCRIPT:
                    continue
                for line in path.read_text(encoding="utf-8").splitlines():
                    command = line.partition(".github/retry-download.sh ")[2]
                    if command or needs_it.search(line):
                        found += 1
                        with self.subTest(file=path.name, line=line.strip()):
                            self.assertIsNotNone(allowed.match(command))
        self.assertGreaterEqual(found, 17)

    @unittest.skipUnless(os.name == "posix", "runs a Bash script with a replaced sleep")
    def test_gives_up_after_three_attempts_with_the_real_exit_code(self):
        for good, code, wanted in ((1, 0, "try"), (2, 0, "try 10 try"), (3, 0, "try 10 try 20 try"),
                                   (4, 7, "try 10 try 20 try")):
            with self.subTest(good=good), tempfile.TemporaryDirectory() as temp:
                log = Path(temp) / "log"
                for name, text in (("sleep", 'echo "$1" >>"$LOG"'),
                                   ("download", 'echo try >>"$LOG"\n[ "$(grep -c try "$LOG")" -ge "$GOOD" ] || exit 7')):
                    file = Path(temp) / name
                    file.write_text("#!/bin/sh\n" + text + "\n")
                    file.chmod(0o755)
                env = dict(os.environ, PATH=f"{temp}{os.pathsep}{os.environ['PATH']}", LOG=str(log), GOOD=str(good))
                result = subprocess.run(["bash", self.SCRIPT, "download"], env=env, capture_output=True)
                self.assertEqual((result.returncode, " ".join(log.read_text().split())), (code, wanted))


if __name__ == "__main__":
    unittest.main()
