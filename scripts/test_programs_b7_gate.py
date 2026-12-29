from importlib.util import module_from_spec, spec_from_file_location
from pathlib import Path
import json
import re
import shlex
import subprocess
import sys
import tempfile
import time
import unittest


ROOT = Path(__file__).resolve().parent.parent


def load(name):
    spec = spec_from_file_location(name, ROOT / "tests/programs" / (name + ".py"))
    mod = module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


CHECK = load("check")
ARGV0 = load("argv0_fixture")


def mutation_targets(workflow):
    """Read the explicit program compare controls, never execute workflow shell."""
    block = re.search(r"(?ms)^  programs:\n(.*?)(?=^  [a-z][\w-]*:\n|\Z)", workflow)
    if not block:
        raise ValueError("Missing programs workflow job")
    flag_pattern = r"(?<![\w-])--mutate(?:-label|-exit)?(?=\s|=|$)"
    targets = []
    checked_flags = 0
    for step in re.split(r"(?m)^(?=      - )", block.group(1)):
        branches = {}
        loops = {}
        loop_used = {}
        # The checked workflow uses explicit category branches and a literal
        # list loop. Fail closed if a dynamic value cannot be resolved.
        logical = re.sub(r"\\\n[ \t]*", " ", step)
        for number, line in enumerate(logical.splitlines()):
            body = line.lstrip()
            if not body or body.startswith("#"):
                continue
            indent = len(line) - len(body)
            branches = {i: value for i, value in branches.items() if i < indent}
            loops = {i: value for i, value in loops.items() if i < indent}
            branch = re.fullmatch(r'(?:if|elif) \[\[ "\$CATEGORY" == ([\w-]+) \]\]; then', body)
            if branch:
                branches[indent] = branch.group(1)
            loop = re.fullmatch(r"for label in (.+); do", body)
            if loop:
                entries = shlex.split(loop.group(1))
                if not entries or any(not re.fullmatch(r"[\w/-]+", entry) for entry in entries):
                    raise ValueError("Negative-control loop labels must be literal names")
                loops[indent] = number, entries
                loop_used[number] = False
            if not re.search(flag_pattern, body):
                continue
            tokens = shlex.split(body)
            if "tests/programs/check.py" not in tokens or "compare" not in tokens:
                raise ValueError("Unrecognized program mutation command")

            def option(name):
                matching = [i for i, item in enumerate(tokens)
                            if item == name or item.startswith(name + "=")]
                if len(matching) > 1:
                    raise ValueError(f"Duplicate {name} option")
                if not matching:
                    return None
                i = matching[0]
                if tokens[i] == name:
                    if i + 1 == len(tokens) or tokens[i + 1].startswith("--"):
                        raise ValueError(f"Missing argument for {name}")
                    return tokens[i + 1]
                return tokens[i].split("=", 1)[1]

            if "--mutate" in tokens:
                raise ValueError("Negative control may not use an implicit first record")
            label = option("--mutate-label")
            exit_case = option("--mutate-exit")
            if (label is None) == (exit_case is None):
                raise ValueError("Every mutation must name exactly one value or exit")
            category = option("--category")
            if category == "$CATEGORY":
                if not branches:
                    raise ValueError("Cannot resolve mutation category branch")
                category = branches[max(branches)]
            if not category or not re.fullmatch(r"[\w-]+", category):
                raise ValueError("Mutation requires an explicit category")
            checked_flags += 1
            if label == "$label":
                if not loops:
                    raise ValueError("Cannot resolve mutation label loop")
                loop_id, entries = loops[max(loops)]
                loop_used[loop_id] = True
                targets.extend(("label", entry, category) for entry in entries)
            elif label is not None:
                targets.append(("label", label, category))
            else:
                targets.append(("exit", exit_case, category))
        if not all(loop_used.values()):
            raise ValueError("Unvalidated negative-control label list")
    if checked_flags != len(re.findall(flag_pattern, workflow)) or not targets:
        raise ValueError("Missing or unsupported workflow mutation control")
    return targets


def check_mutation_categories(workflow, labels, exits):
    for kind, name, category in mutation_targets(workflow):
        actual = (labels if kind == "label" else exits).get(name)
        if actual != category:
            raise ValueError(f"Negative-control {kind} {name} not in {category} (actual category: {actual})")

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

    def test_program_negative_controls_name_real_values_in_their_shards(self):
        spec = json.loads((ROOT / "tests/programs/expectations.json").read_text())
        workflow = (ROOT / ".github/workflows/ci.yml").read_text()
        exits = {name: case["category"] for name, case in spec["cases"].items()}
        labels = {row["label"]: exits[row["group"]] for row in CHECK.spec_records(spec)}
        check_mutation_categories(workflow, labels, exits)
        # Reproduce the actual wrong-shard selection, without running a guest.
        for before, after in (
            ("--mutate-label openat/1", "--mutate-label futex-requeue/futex/56/t0/r0"),
            ("--mutate-label openat/1", "--mutate-label no-such-observation/1"),
            ("for label in monotonic-clock/clock_gettime/4/t0/r0",
             "for label in futex-requeue/futex/56/t0/r0"),
            ("--mutate-exit self-signal", "--mutate-exit exec-host-fixture"),
        ):
            with self.subTest(after=after):
                self.assertIn(before, workflow)
                with self.assertRaisesRegex(ValueError, "not in"):
                    check_mutation_categories(workflow.replace(before, after, 1), labels, exits)

    def test_hot_signal_waits_until_the_loop_has_run(self):
        def start(*command):
            proc = subprocess.Popen(command)
            self.addCleanup(proc.wait)
            self.addCleanup(proc.kill)
            return proc
        busy = start(sys.executable, "-I", "-c", "while True: pass")
        before = CHECK.main_thread_cpu_ticks(busy.pid)
        CHECK.wait_for_cpu_time(busy, time.monotonic() + 60)
        self.assertGreaterEqual(CHECK.main_thread_cpu_ticks(busy.pid), before + 5)
        # A process that never gets into a loop must not get the signal.
        idle = start("sleep", "600")
        with self.assertRaisesRegex(RuntimeError, "did not use the CPU"):
            CHECK.wait_for_cpu_time(idle, time.monotonic() + 0.5)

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

    def test_android_display_name_summary_has_to_match_the_raw_receipts(self):
        def rows(name, path):
            words = name.encode().ljust(24, b"\x00")
            data = [(172, 410, 123, 0, 0), (172, 411, 123, 0, 0), (78, 410, len(path), 0, 0),
                    (221, 411, 2, 0, 0), (221, 412, len(name), 0, 0), (221, 413, 1, 0, 0)]
            data += [(221, 414+i, int.from_bytes(words[i*8:(i+1)*8], "little"), 0, 0)
                     for i in range(3)]
            return b"".join(ARGV0.ROW.pack(*row) for row in data)

        with tempfile.TemporaryDirectory() as temporary:
            base = Path(temporary)
            reports = {}
            for part, mode, root in (("argv0-reference", "native", "/tmp/native-"),
                                     ("argv0", "android", "/data/local/tmp/digitalis-argv0-ci/")):
                (base / part).mkdir()
                reports[mode] = {"mode": mode, "probe_sha256": "a" * 64, "cases": {}}
                for case, name in ARGV0.CASES.items():
                    path = (root + case + "/" + ARGV0.IMAGE).encode()
                    reports[mode]["cases"][case] = ARGV0.retain(
                        base / part, case, rows(name, path), b"B7_SELF_IMAGE=" + path + b"\n", 53,
                        root + case, name)
                ARGV0.save(base / part / "results.json", reports[mode])
            report = reports["android"]
            stored = {"status": "observed", "expected": ARGV0.expected("ordinary-worker"),
                      "actual": ARGV0.expected("ordinary-worker")}
            ARGV0.verify_android_case(base, report, stored, "label")
            with self.assertRaises(ValueError):
                ARGV0.verify_android_case(base, report, dict(stored, status="error"), "label")
            with self.assertRaises(ValueError):
                ARGV0.verify_android_case(base, report, dict(
                    stored, actual=ARGV0.expected("arm-target")), "label")
            # The runner looked for the program under its argv[0] and gave up.
            report["cases"]["label"] = ARGV0.retain(
                base / "argv0", "label", ARGV0.ROW.pack(172, 410, 123, 0, 0),
                b"Unable to get realpath of ordinary-worker", 255,
                "/data/local/tmp/digitalis-argv0-ci/label", "ordinary-worker")
            self.assertFalse(report["cases"]["label"]["passed"])
            with self.assertRaises(ValueError):
                ARGV0.verify_android_case(base, report, stored, "label")

if __name__ == "__main__":
    unittest.main()

