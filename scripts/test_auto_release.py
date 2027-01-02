"""Offline tests of when auto_release.py releases; all Git writes are temporary."""
import io
import json
import os
from pathlib import Path
import subprocess
import tarfile
import tempfile
import unittest
import zipfile

import auto_release as auto


def zipped(**files):
    out = io.BytesIO()
    with zipfile.ZipFile(out, "w") as archive:
        for name, data in files.items():
            archive.writestr(name.replace("__", "."), data)
    return zipfile.ZipFile(out)


class Hub:
    """A repository whose main was built and measured at self.built."""

    def __init__(self, head, built, slowdown=1.0):
        self.heads, self.queue, self.released = [head, head], [0, 0], b"old"
        self.checks = [{"id": 1, "head_sha": built, "status": "completed", "conclusion": "success"}]
        if built != head:
            self.checks.insert(0, {"id": 2, "head_sha": head, "status": "completed", "conclusion": "success"})
        raw = io.BytesIO()
        with tarfile.open(fileobj=raw, mode="w:gz") as tar:
            tar.addfile(tarfile.TarInfo("perf/waivers"))
        row = json.dumps({"k": "sort", "t": {"base": 1, "again": 1, "new": slowdown}}).encode()
        self.files = {"built-SHA256SUMS": zipped(SHA256SUMS=b"new"), "perf-builds": zipped(perf__tar__gz=raw.getvalue())}
        self.files.update({f"perf-result-{i}": zipped(**{f"{i}__jsonl": row, f"{i}__cpu": b"x"}) for i in (1, 2, 3)})

    def main_head(self):
        return self.heads.pop(0) if len(self.heads) > 1 else self.heads[0]

    def queued(self):
        return self.queue.pop(0) if len(self.queue) > 1 else self.queue[0]

    def runs(self):
        return self.checks

    def artifacts(self, run):
        return {name: name for name in self.files} if run == 1 else {}

    def artifact(self, name):
        return self.files[name]

    def released_sums(self, tag):
        return self.released


class AutoReleaseTest(unittest.TestCase):
    def setUp(self):
        start = Path.cwd()
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        os.chdir(temp.name)
        self.addCleanup(os.chdir, start)
        for args in (("init", "--quiet", "-b", "main"), ("config", "user.name", "Fixture"), ("config", "user.email", "fixture@example.invalid"),
                     ("config", "commit.gpgsign", "false"), ("config", "core.autocrlf", "false")):
            self.git(*args)
        self.commit("changelog.d/old.feat.md", "旧\nOld\n")
        self.git("tag", "v1.2.9")
        self.head = self.commit("src/a.cc", "1")

    @staticmethod
    def git(*args):
        return subprocess.check_output(["git", *args], encoding="utf-8").strip()

    def commit(self, name, text):
        path = Path(name)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8", newline="\n")
        self.git("add", "-A")
        self.git("commit", "--quiet", "-m", name)
        return self.git("rev-parse", "HEAD")

    def waits(self, hub, reason):
        with self.assertRaisesRegex(auto.Wait, reason):
            auto.decide(hub)

    def test_third_number_for_a_fix_and_second_for_something_new(self):
        self.assertEqual(auto.decide(Hub(self.head, self.head)), ("v1.2.10", self.head))
        for kind, tag in (("fix", "v1.2.10"), ("remove", "v1.3.0")):
            head = self.commit(f"changelog.d/x.{kind}.md", "新\nNew\n")
            self.assertEqual(auto.decide(Hub(head, head)), (tag, head))

    def test_waits_for_the_queue_main_and_the_last_release(self):
        hub = Hub(self.head, self.head)
        hub.queue = [2]
        self.waits(hub, "2 pull requests")
        hub = Hub(self.head, self.head)
        hub.queue = [0, 1]
        self.waits(hub, "another pull request")
        hub = Hub(self.head, self.head)
        hub.heads = ["f" * 40]
        self.waits(hub, "moved on")
        hub = Hub(self.head, self.head)
        hub.released = None
        self.waits(hub, "v1.2.9 is not finished")
        hub = Hub(self.head, self.head)
        hub.checks[0].update(status="in_progress", conclusion=None)
        self.waits(hub, "still running")

    def test_nothing_new(self):
        hub = Hub(self.head, self.head)
        hub.released = b"new"
        self.waits(hub, "same as v1.2.9")
        self.git("tag", "v1.2.10")
        self.waits(Hub(self.head, self.head), "v1.2.10 is main")
        head = self.commit("README.md", "x")
        hub = Hub(head, self.head)
        hub.checks.pop()
        self.waits(hub, "nothing in the component changed")

    def test_uses_an_older_build_only_when_the_sources_are_the_same(self):
        head = self.commit("README.md", "x")
        self.assertEqual(auto.decide(Hub(head, self.head)), ("v1.2.10", head))
        head = self.commit("src/a.cc", "2")
        with self.assertRaisesRegex(ValueError, "after .* its last build"):
            auto.decide(Hub(head, self.head))

    def test_stops_when_checks_failed_or_it_is_slower(self):
        hub = Hub(self.head, self.head)
        hub.checks[0]["conclusion"] = "failure"
        with self.assertRaisesRegex(ValueError, "did not pass"):
            auto.decide(hub)
        with self.assertRaisesRegex(ValueError, "slower than the last release.*sort"):
            auto.decide(Hub(self.head, self.head, slowdown=1.06))
        self.assertTrue(auto.decide(Hub(self.head, self.head, slowdown=1.04)))

    def test_speed_results_missing(self):
        hub = Hub(self.head, self.head)
        for i in (1, 2, 3):  # not measured: the Linux runner has the same bytes, only Android files changed
            del hub.files[f"perf-result-{i}"]
        self.assertTrue(auto.decide(hub))
        del hub.files["perf-builds"]
        with self.assertRaisesRegex(ValueError, "not kept"):
            auto.decide(hub)

    def test_a_malformed_line_stops_before_the_tag(self):
        head = self.commit("changelog.d/x.fix.md", "只有一行\n")
        with self.assertRaisesRegex(ValueError, "two lines"):
            auto.decide(Hub(head, head))


if __name__ == "__main__":
    unittest.main()