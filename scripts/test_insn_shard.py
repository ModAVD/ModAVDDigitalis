import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
INSN = ROOT / "tests" / "insn"
spec = importlib.util.spec_from_file_location("insn_shard", INSN / "shard.py")
shard = importlib.util.module_from_spec(spec)
spec.loader.exec_module(shard)

# Stands in for oracle.py, check.py and the others: writes down how it was called and breaks where it was told to.
FAKE = '''
import json, os, sys
from pathlib import Path
name, args = Path(sys.argv[0]).stem, sys.argv[1:]
value = lambda flag: args[args.index(flag) + 1] if flag in args else None
before = sorted(path.name for path in Path().iterdir())
if name == "oracle":
    category, stage = value("--category"), "native"
    Path("reference").mkdir()
    Path("reference/manifest.json").write_text(json.dumps({"category": category}))
else:
    category = json.loads(Path("reference/manifest.json").read_text())["category"]
    stage = value("--mode") or (args[1] if name == "memory-aux" else "interpret-only")
kind = value("--negative") or name
how = json.loads(os.environ["FAKE_BREAK"]).get(f"{category}/{stage}/{kind}")
with open(os.environ["FAKE_LOG"], "a") as log:
    log.write(json.dumps([category, stage, kind, before, Path(os.environ["FAKE_TMP"]).exists(), args]) + "\\n")
if how == "exit":
    sys.exit(3)
if kind == "wrong-value":
    if how == "accept":
        sys.exit(0)
    if how != "other-reason":
        print("negative control: wrong trap PC rejected", file=sys.stderr)
    sys.exit(1)
if kind == "no-heavy":
    print("negative control: absent heavy rejected", file=sys.stderr)
    sys.exit(1)
results = value("--results") or value("--output")
if name in ("check", "supplement") and how != "silent":
    last = "known-failure" if how == "none passed" else "passed"
    Path(results).write_text(json.dumps({"rows": {"0b": {"status": "failed"}, "0c": {"status": last}}}))
'''
QEMU = "qemu-aarch64.exe" if os.name == "nt" else "qemu-aarch64"


class PlanTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        # In a process of its own: tests/insn has module names that other tests use too.
        code = ("import json, sys; sys.path.insert(0, sys.argv[1]); import descriptors, oracle; "
                "print(json.dumps([descriptors.CATEGORIES, oracle.MODES]))")
        out = subprocess.run([sys.executable, "-I", "-B", "-c", code, str(INSN)], check=True, capture_output=True)
        cls.categories, cls.modes = json.loads(out.stdout)

    def check_plan(self, categories):
        plan = shard.plan(categories)
        self.assertEqual((len(plan["native"]), len(plan["guest"])), (4, 8))
        for jobs in plan.values():
            self.assertEqual(sorted(name for job in jobs for name in job["categories"].split()), sorted(categories))
            self.assertEqual([job["shard"] for job in jobs], list(range(1, len(jobs) + 1)))
        native = {job["shard"]: job for job in plan["native"]}
        for job in plan["guest"]:
            names = job["categories"].split()
            self.assertLessEqual(set(names), set(native[job["native"]]["categories"].split()))
            self.assertEqual(job["tables"].split("\n"), [f"/tests/insn/known-fp/{name}--*.json" for name in names])
            self.assertEqual(job["distribution_qemu"], any(not name.startswith(shard.PINNED_QEMU) for name in names))
        for job in plan["native"]:
            self.assertEqual(job["openssl"], bool(set(shard.SUPPLEMENT) & set(job["categories"].split())))
        return plan

    def test_every_category_runs_in_exactly_one_job_of_each_kind(self):
        plan = self.check_plan(self.categories)
        load = [sum(shard.SECONDS.get(name, shard.UNMEASURED)[1] for name in job["categories"].split())
                for job in plan["guest"]]
        self.assertLess(max(load), 1.3 * sum(load) / len(load))

    def test_a_new_category_needs_no_measured_time(self):
        self.check_plan([*self.categories, "brand-new"])

    def test_the_modes_are_those_of_the_checker(self):
        self.assertEqual(list(shard.MODES), self.modes)

    def test_the_known_tables_belong_to_a_category(self):
        names = {path.name.split("--")[0] for path in (INSN / "known-fp").glob("*.json")}
        self.assertLessEqual(names, set(self.categories))

    def test_the_workflow_starts_as_many_jobs_as_planned(self):
        text = (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
        self.assertIn(f"name: ARM reference (${{{{ matrix.shard }}}} of {shard.NATIVE_SHARDS})", text)
        self.assertIn(f"name: Instruction (${{{{ matrix.shard }}}} of {shard.GUEST_SHARDS})", text)


class RunTest(unittest.TestCase):
    CATEGORIES = ["logical", "add-sub", "sys-traps", "mem-pair", "sys-state-hints", "fp-compare"]

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.temp = Path(folder.name).resolve()
        for part in ("fake", "runner/inventory", "pinned", "distribution"):
            (self.temp / part).mkdir(parents=True)
        for name in ("oracle", "check", "memory-aux", "supplement", "negative-inventory"):
            (self.temp / "fake" / f"{name}.py").write_text(FAKE)
        for part in ("pinned", "distribution"):
            (self.temp / part / QEMU).write_text("")
            (self.temp / part / QEMU).chmod(0o755)
        self.guest_tmp = self.temp / "guest-tmp"
        path = str(self.temp / "distribution") + os.pathsep + os.environ["PATH"]
        env = {"PATH": path, "FAKE_LOG": str(self.temp / "log"), "FAKE_TMP": str(self.guest_tmp),
               "GITHUB_STEP_SUMMARY": str(self.temp / "summary.md")}
        for patch in (mock.patch.dict(os.environ, env), mock.patch.object(shard, "HERE", self.temp / "fake"),
                      mock.patch.object(shard, "BINFMT", self.temp / "binfmt"),
                      mock.patch.object(shard, "make_guest_tmp", self.guest_tmp.mkdir)):
            patch.start()
            self.addCleanup(patch.stop)

    def run_shard(self, command, broken=None, categories=None):
        """Exit code, printed text and the calls as {(category, stage, kind): (files before, temporary folder, args)}."""
        (self.temp / "log").write_text("")
        arguments = ["shard.py", command, "--categories", " ".join(categories or self.CATEGORIES), "--runner",
                     str(self.temp / "runner"), "--work", str(self.temp / f"work-{command}"), "--out",
                     str(self.temp / command)]
        if command == "guest":
            arguments += ["--references", str(self.temp / "native"), "--pinned-qemu", str(self.temp / "pinned")]
        else:
            arguments += ["--", "--seed", "54017"]
        text = io.StringIO()
        with (mock.patch.object(sys, "argv", arguments), contextlib.redirect_stdout(text),
              mock.patch.dict(os.environ, {"FAKE_BREAK": json.dumps(broken or {})})):
            code = shard.main()
        self.order = [json.loads(line) for line in (self.temp / "log").read_text().splitlines()]
        return code, text.getvalue(), {tuple(call[:3]): call[3:] for call in self.order}

    def test_everything_passes(self):
        code, _, calls = self.run_shard("native")
        self.assertEqual(code, 0)
        self.assertEqual({key[0] for key in calls if key[2] == "oracle"}, set(self.CATEGORIES))
        self.assertIn("--seed", calls["logical", "native", "oracle"][2])
        self.assertIn(("sys-traps", "native", "wrong-value"), calls)
        code, text, calls = self.run_shard("guest")
        self.assertEqual(code, 0, text)
        self.assertIn("24 of 24 planned stages ran, 0 failed or missing", text)
        for category in self.CATEGORIES:
            for stage in ("qemu", *shard.MODES):
                self.assertIn((category, stage, "check"), calls)
            self.assertIn((category, "interpret-only", "wrong-value"), calls)
        for stage in ("qemu", *shard.MODES):
            self.assertIn(("mem-pair", stage, "memory-aux"), calls)
            self.assertIn(("sys-state-hints", stage, "supplement"), calls)
        self.assertIn(("add-sub", "two-gear", "no-heavy"), calls)
        self.assertIn(("add-sub", "interpret-only", "negative-inventory"), calls)
        self.assertEqual(calls["logical", "interpret-only", "wrong-value"][2][-3], "0c")
        for category in self.CATEGORIES:
            self.assertTrue((self.temp / "guest/answers" / f"insn-answers-{category}" / "answers.tar.gz").is_file())
            for mode in shard.MODES:
                self.assertTrue((self.temp / "guest/results" / f"insn-results-{category}-{mode}" / f"{mode}.json").is_file())

    def test_every_stage_starts_clean_and_interpret_only_runs_without_the_profile_folder(self):
        self.run_shard("native")
        _, _, calls = self.run_shard("guest")
        for (category, stage, kind), (before, folder, _) in calls.items():
            with self.subTest(category=category, stage=stage, kind=kind):
                if kind == "check":
                    self.assertEqual(before, ["reference"])
                self.assertEqual(folder, stage in shard.MODES[1:])
        self.assertEqual([call[1] for call in self.order if call[2] == "check"],
                         [stage for stage in ("qemu", *shard.MODES) for _ in self.CATEGORIES])

    def test_one_failure_turns_the_job_red_and_the_others_still_run(self):
        self.run_shard("native")
        cases = [("add-sub", "qemu", "check"), ("mem-pair", "qemu", "memory-aux"), ("sys-state-hints", "qemu", "supplement"),
                 *[("add-sub", mode, "check") for mode in shard.MODES], ("mem-pair", "two-gear", "memory-aux"),
                 ("sys-state-hints", "two-gear", "supplement"), ("add-sub", "interpret-only", "negative-inventory")]
        for number, case in enumerate(cases):
            with self.subTest(case=case):
                for part in ("work-guest", "guest", "guest-tmp"):
                    if (self.temp / part).exists():
                        (self.temp / part).rename(self.temp / f"{part}-{number}")
                categories = ["logical", case[0], "fp-compare"]  # the broken one in the middle
                code, text, calls = self.run_shard("guest", {"/".join(case): "exit"}, categories)
                self.assertEqual(code, 1)
                self.assertIn(f"::error title={case[0]} / {case[1]}::", text)
                self.assertIn("12 of 12 planned stages ran, 1 failed or missing", text)
                for category in categories:
                    for stage in ("qemu", *shard.MODES):
                        self.assertIn((category, stage, "check"), calls)

    def test_a_failed_reference_is_red_in_the_native_job(self):
        for number, case in enumerate(("add-sub/native/oracle", "add-sub/native/check", "mem-pair/native/memory-aux",
                                       "sys-state-hints/native/supplement")):
            with self.subTest(case=case):
                if number:
                    for part in ("work-native", "native"):
                        (self.temp / part).rename(self.temp / f"{part}-{number}")
                code, text, calls = self.run_shard("native", {case: "exit"})
                self.assertEqual(code, 1)
                self.assertIn("6 of 6 planned stages ran, 1 failed or missing", text)
                self.assertIn(("fp-compare", "native", "check"), calls)

    def test_steps_after_a_failure(self):
        # Like the workflow steps before: the extra checks have their own results, so they still run.
        self.run_shard("native")
        _, _, calls = self.run_shard("guest", {"mem-pair/interpret-only/check": "exit", "add-sub/two-gear/check": "exit",
                                               "sys-state-hints/two-gear/check": "exit"})
        self.assertIn(("mem-pair", "interpret-only", "memory-aux"), calls)
        self.assertIn(("sys-state-hints", "two-gear", "supplement"), calls)
        self.assertNotIn(("add-sub", "two-gear", "no-heavy"), calls)

    def test_a_broken_negative_control_is_red(self):
        self.assertEqual(self.run_shard("native", {"sys-traps/native/wrong-value": "accept"})[0], 1)
        for number, (kind, how, message) in enumerate((("wrong-value", "accept", "a wrong result was accepted"),
                                                       ("wrong-value", "other-reason", "failed for another reason"),
                                                       ("check", "none passed", "there is no value to change"))):
            with self.subTest(how=how):
                if number:
                    for part in ("work-guest", "guest", "guest-tmp"):
                        (self.temp / part).rename(self.temp / f"{part}-{number}")
                code, text, _ = self.run_shard("guest", {f"fp-compare/interpret-only/{kind}": how}, ["logical", "fp-compare"])
                self.assertEqual(code, 1)
                self.assertIn(message, text)

    def test_a_stuck_command_is_stopped(self):
        with mock.patch.object(shard, "LIMIT", 1), contextlib.redirect_stdout(io.StringIO()):
            stopped = shard.execute([sys.executable, "-c", "import time; time.sleep(3600)"], self.temp)
        self.assertEqual(stopped, "stopped after 1 seconds")
        execute = shard.execute
        self.run_shard("native", categories=["logical", "fp-compare"])
        for number, stuck in enumerate(("lite-translate-or-interpret.json", "wrong-value")):
            with self.subTest(stuck=stuck):
                if number:
                    for part in ("work-guest", "guest", "guest-tmp"):
                        (self.temp / part).rename(self.temp / f"{part}-{number}")
                stop = lambda command, cwd, *rest: (stopped if stuck in command and cwd.name == "logical"
                                                    else execute(command, cwd, *rest))
                with mock.patch.object(shard, "execute", stop):
                    code, text, calls = self.run_shard("guest", categories=["logical", "fp-compare"])
                self.assertEqual(code, 1)
                self.assertIn("8 of 8 planned stages ran, 1 failed or missing", text)
                self.assertIn(("fp-compare", "two-gear", "check"), calls)

    def test_missing_input_or_output_is_red(self):
        self.run_shard("native", categories=["fp-compare"])
        code, text, calls = self.run_shard("guest", categories=["fp-compare", "vector-00"])
        self.assertEqual(code, 1)
        self.assertIn("::error title=vector-00 / qemu::", text)
        self.assertIn(("fp-compare", "two-gear", "check"), calls)
        for part in ("work-guest", "guest", "guest-tmp"):
            (self.temp / part).rename(self.temp / f"{part}-1")
        code, text, _ = self.run_shard("guest", {"fp-compare/two-gear/check": "silent"}, ["fp-compare"])
        self.assertEqual(code, 1)
        self.assertIn("results: no result file", text)

    def test_a_stage_that_did_not_run_is_red(self):
        with contextlib.redirect_stdout(io.StringIO()):
            for expected, code in (([("logical", "qemu")], 0), ([("logical", "qemu"), ("logical", "two-gear")], 1), ([], 1)):
                with self.subTest(expected=expected):
                    one = shard.Shard(self.temp / f"finish-{len(expected)}")
                    if expected:
                        with one.task("logical", "qemu"):
                            pass
                    self.assertEqual(one.finish(expected), code)

    def test_the_wrong_qemu_is_an_error(self):
        pinned, other = self.temp / "pinned", self.temp / "distribution"
        for category, path, right in (("sys-traps", other, True), ("logical", other, True), ("logical", pinned, False),
                                      ("logical", self.temp / "empty", False)):
            with self.subTest(category=category, path=path.name), mock.patch.dict(os.environ, {"PATH": str(path)}):
                if right:
                    first = shard.qemu_environment(category, pinned)["PATH"].split(os.pathsep)[0]
                    self.assertEqual(first, str(pinned if category == "sys-traps" else other))
                else:
                    self.assertRaises(RuntimeError, shard.qemu_environment, category, pinned)
        (pinned / QEMU).unlink()
        with mock.patch.dict(os.environ, {"PATH": str(other)}):
            self.assertRaises(RuntimeError, shard.qemu_environment, "sys-traps", pinned)

    def test_an_exception_is_a_failure_of_its_category_only(self):
        self.run_shard("native", categories=["sys-traps", "logical"])
        (self.temp / "pinned" / QEMU).unlink()
        code, text, calls = self.run_shard("guest", categories=["sys-traps", "logical"])
        self.assertEqual(code, 1)
        self.assertIn("::error title=sys-traps / qemu::shard.py: RuntimeError: wrong qemu-aarch64 for sys-traps", text)
        self.assertIn("8 of 8 planned stages ran, 1 failed or missing", text)
        self.assertIn(("logical", "two-gear", "check"), calls)

    def test_arm64_programs_must_not_start_through_qemu(self):
        self.run_shard("native")
        (self.temp / "binfmt").mkdir()
        (self.temp / "binfmt/qemu-aarch64").write_text("")
        with self.assertRaises(SystemExit) as stopped:
            self.run_shard("guest")
        self.assertNotIn(stopped.exception.code, (0, None))


if __name__ == "__main__":
    unittest.main()
