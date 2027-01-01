#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""CI-only checks of the Android coverage baseline policy."""
import unittest
import base64
import contextlib
import hashlib
import io
import sys
import json
import re
from pathlib import Path
import tempfile
from coverage import monotonic, rows, retirement_errors, retirement_rows, active_retirements, same_value, collect_receipts, measurement_error, verify_negative_controls
from coverage import returned_rows, return_errors, measured_counts
from coverage import names, names_check, not_tested_rows, not_tested_items, partition_errors
from platform_health import (FEATURES, REQUESTED, EXTENSIONS, feature_lines, health_errors,
                             process_identity, PlatformGuard, ProcessIdentityError, connection_dropped, restart_adbd, SYSTEM_SERVER_COUNT)

# Fork line and PIDs as recorded on API 37 when `pidof zygote64` gave "432 2513".
# The ps table around those PIDs is written by hand; CI saves the real one.
MAIN_PIDS = {"surfaceflinger": "493", "system_server": "651", "zygote64": "432"}
PROCESS_TABLE = ("  PID  PPID NAME                        ARGS\n"
                 "    1     0 init                        init second_stage\n"
                 "  432     1 zygote64                    zygote64\n"
                 "  493     1 surfaceflinger              surfaceflinger\n"
                 "  651   432 system_server               system_server\n"
                 " 1166   432 webview_zygote              webview_zygote\n")
FORK_ROW = " 2513   432 zygote64                    zygote64\n"
FORK_LOG = "12-28 01:32:00.237   432   432 D Zygote  : Forked child process 2513\n"


EXTRA_SYSTEM_ROW = " 3034     1 system_server               system_server\n"
SECOND_MAIN_SYSTEM_ROW = " 3034   432 system_server               system_server\n"


def fake_stat(pid, parent, ticks="12345"):
    # proc/stat fields 3 (state), 4 (PPID), 5..21, 22 (starttime).
    return f"{pid} (system_server) " + " ".join(["S", parent] + ["0"]*17 + [ticks]) + "\n"


class FakeGuard(PlatformGuard):
    """Answer the guard's read-only adb queries from fixed text."""
    def __init__(self, directory):
        super().__init__("emulator-5560", directory, pause=self.advance)
        self.table, self.log = PROCESS_TABLE, ""
        self.ticks, self.elapsed = "12345", 0
        self.recheck_actions, self.later_logs = [], []

    def advance(self, seconds):
        if seconds != 1:
            raise AssertionError(f"Unexpected recheck delay {seconds}")
        self.elapsed += seconds
        if self.recheck_actions:
            self.table, self.ticks = self.recheck_actions.pop(0)
        if self.later_logs:
            self.log = self.later_logs.pop(0)

    def adb(self, *args):
        if args == ("shell", "cat", "/proc/sys/kernel/random/boot_id"):
            return "11111111-2222-3333-4444-555555555550\n"
        if args[:2] == ("shell", "cat") and args[2].startswith("/proc/") and args[2].endswith("/stat"):
            pid = args[2].split("/")[2]
            row = next(line.split() for line in self.table.splitlines()[1:] if line.split()[0] == pid)
            return fake_stat(pid, row[1], self.ticks)
        if args[:2] == ("shell", "date"):
            return f"2026-01-01T00:00:{self.elapsed:02d}Z\n"

        if args[:2] == ("shell", "ps"):
            return self.table
        if args[:3] == ("logcat", "-b", "all"):
            return self.log
        if args[:3] in (("logcat", "-b", "crash"), ("logcat", "-b", "system")):
            return ""
        if args == ("shell", "getprop", SYSTEM_SERVER_COUNT):
            return "1\n"
        if args[:2] == ("shell", "dumpsys"):
            return "GL_EXT_foo " + " ".join(sorted(EXTENSIONS)) + "\n"
        raise AssertionError(f"Unexpected adb query: {args}")


def good_health(path, prior=False):
    lines = []
    for feature, gfx_name in FEATURES.items():
        lines.append(f"INFO | Feature '{feature}' (121) is overridden to 'enabled'")
        lines.append(f"DEBUG | gfxstreamFeature:{gfx_name} = 1")
    original = "\n".join(lines) + "\n"
    (path / "emulator.log").write_text(original)
    def segment(index):
        identity = {"boot_id": f"11111111-2222-3333-4444-55555555555{index}",
                    "pids": {"surfaceflinger": "494", "system_server": "645", "zygote64": "430"},
                    "system_server_start_ticks": "12345"}
        clock = ["2026-01-01T00:00:00Z", identity["boot_id"]]
        for phase in ("start", "end"):
            (path / f"platform-boot-{index}-crash-{phase}.txt").write_text("")
            (path / f"platform-boot-{index}-system-{phase}.txt").write_text("")
            (path / f"platform-boot-{index}-system-server-count-{phase}.txt").write_text("1\n")
            (path / f"platform-boot-{index}-surfaceflinger-{phase}.txt").write_text(
                "GL_EXT_foo " + " ".join(sorted(EXTENSIONS)) + "\n")
            (path / f"platform-boot-{index}-processes-{phase}.txt").write_text(
                "PID PPID NAME ARGS\n430 1 zygote64 zygote64\n"
                "494 1 surfaceflinger /system/bin/surfaceflinger\n"
                "645 430 system_server system_server\n")
            (path / f"platform-boot-{index}-zygote-log-{phase}.txt").write_text("")
            (path / f"platform-boot-{index}-clock-{phase}.txt").write_text("\n".join(clock) + "\n")
            (path / f"platform-boot-{index}-system-server-stat-{phase}.txt").write_text(fake_stat("645", "430"))
        return {"start": identity, "end": json.loads(json.dumps(identity)),
                "errors": [], "status": "passed", "system_server_counts": {"start": "1", "end": "1"},
                "guest_extensions": {"start": sorted(EXTENSIONS), "end": sorted(EXTENSIONS)},
                "process_evidence": {phase: {"samples": [{"identity": json.loads(json.dumps(identity)),
                                    "children": [], "extra_system_servers": [], "clock": clock}]}
                                    for phase in ("start", "end")},
                "transient_system_servers": []}
    prior_boots = [segment(0)] if prior else []
    return {"requested": REQUESTED, "feature_lines": feature_lines(original),
            "prior_boots": prior_boots, **segment(len(prior_boots))}


class CoveragePolicy(unittest.TestCase):
    def test_inventory_correction_can_add_only_new_pending(self):
        older_pending = {"forward:libc:a"}
        older_checked = {"boot:android17-x86_64"}
        scenarios = {"boot:android17-x86_64"}
        errs = monotonic(older_pending | {"jnienv:GetVersion"}, older_checked,
                         scenarios, older_pending, older_checked, scenarios)
        self.assertEqual(errs, (set(), set(), set()))

    def test_previously_checked_case_cannot_reopen(self):
        older_pending = {"forward:libc:a"}
        checked = {"program:arm64-numeric"}
        errs = monotonic(older_pending | checked, set(), set(),
                         older_pending, checked, set())
        self.assertEqual(errs[:2], (checked, checked))

    def test_not_tested_rules_are_exact_and_counted(self):
        universe = {"resolve:libx:a", "resolve:libx:b", "resolve:liby:a", "forward:libx:a"}
        both = names_check({"resolve:libx:a", "resolve:libx:b"})
        self.assertEqual(both, "835cae66afb1d2cb")  # sha256sum of the two lines without a final line feed
        rules = not_tested_rows(f"# comment\nresolve:libx:*\t2\t{both}\tinternal library\nforward:libx:a\t1\t-\thook\n", "fixture")
        self.assertEqual(not_tested_items(rules, universe),
                         ({"resolve:libx:a", "resolve:libx:b", "forward:libx:a"}, []))
        # A name the source adds under a rule, or drops, is reported, not absorbed.
        self.assertIn("covers 3 items, not 2: resolve:libx:*",
                      "".join(not_tested_items(rules, universe | {"resolve:libx:new"})[1]))
        self.assertIn("covers 0 items, not 1: forward:libx:a",
                      "".join(not_tested_items(rules, universe - {"forward:libx:a"})[1]))
        # One name replaced by another: the number stays right.
        replaced = universe - {"resolve:libx:b"} | {"resolve:libx:new"}
        self.assertEqual([error.split(": now")[0] for error in not_tested_items(rules, replaced)[1]],
                         ["Not-tested rule covers other names than listed: resolve:libx:*"])
        twice = not_tested_rows(f"resolve:libx:*\t2\t{both}\tone\nresolve:libx:a\t1\t-\ttwo\n", "fixture")
        self.assertIn("two not-tested rules: resolve:libx:a", "".join(not_tested_items(twice, universe)[1]))
        for bad in (f"resolve:libx:*\t2\t{both}\t\n", f"resolve:libx:*\t0\t{both}\tno\n", "resolve:libx:*\tno count\n",
                    f"*\t4\t{both}\teverything\n", f"resolve:*:a\t2\t{both}\tinner star\n", "forward:libx:a\t2\t-\tnot one\n",
                    "resolve:libx:*\t2\t-\tno check value\n", f"forward:libx:a\t1\t{both}\tneeds none\n",
                    f"resolve:libx:*\t2\t{both}\tone\nresolve:libx:*\t2\t{both}\tagain\n"):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                not_tested_rows(bad, "fixture")

    def test_three_lists_are_exactly_the_inventory(self):
        required = {"a:1", "a:2", "a:3"}
        def problems(checked, pending, excluded, before=frozenset()):
            return {title: items for title, items in
                    partition_errors(required, checked, pending, excluded, before) if items}
        self.assertEqual(problems({"a:1"}, {"a:2"}, {"a:3"}), {})
        self.assertEqual(problems({"a:1"}, {"a:2"}, set()), {"Listed in no list": {"a:3"}})
        for lists in (({"a:1", "a:3"}, {"a:2"}, {"a:3"}), ({"a:1"}, {"a:2", "a:3"}, {"a:3"}),
                      ({"a:1", "a:3"}, {"a:2", "a:3"}, set())):
            self.assertEqual(problems(*lists), {"Listed in more than one list": {"a:3"}})
        self.assertEqual(problems({"a:1"}, {"a:2"}, {"a:3", "a:4"}), {"Listed but not in the inventory": {"a:4"}})
        # Leaving the pending list this way is fine, leaving the checked list is not.
        self.assertEqual(problems({"a:1"}, {"a:2"}, {"a:3"}, {"a:1"}), {})
        self.assertEqual(problems({"a:1"}, {"a:2"}, {"a:3"}, {"a:3"}),
                         {"Checked before, now excluded from testing": {"a:3"}})

    def test_repository_lists_do_not_overlap(self):
        here = Path(__file__).resolve().parent
        checked = names((here / "checked.txt").read_text(), "checked")
        pending = names((here / "not-yet-tested.txt").read_text(), "pending")
        rules = not_tested_rows((here / "not-tested.tsv").read_text(), "not-tested")
        self.assertFalse(checked & pending)
        self.assertEqual(not_tested_items(rules, checked | pending)[0], set())

    def test_the_summary_program_applies_the_three_list_gate(self):
        import coverage
        from unittest import mock
        lists = {"checked.txt": "boot:a\n", "not-yet-tested.txt": "gfx:b\n", "not-tested.tsv": "app:c\t1\t-\tnot public\n",
                 "device-scenarios.txt": "", "retired.tsv": "", "returned.tsv": ""}
        row = {"entry": "boot:a", "expected": 1, "actual": 1, "status": "observed"}
        def run(inventory="app:c\nboot:a\ngfx:b\n", **changed):
            with tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                for name, text in lists.items():
                    (root / name).write_text(changed.get(name.split(".")[0].replace("-", "_"), text))
                (root / "inventory.txt").write_text(inventory)
                argv = ["coverage.py", "--inventory", str(root / "inventory.txt"), "--receipts", str(root)]
                out, status = io.StringIO(), 0
                with mock.patch.object(coverage, "HERE", root), mock.patch.object(sys, "argv", argv), \
                        mock.patch.object(coverage, "collect_receipts", return_value=({"boot:a"}, [], {"boot:a": row})), \
                        mock.patch.object(coverage, "measured_counts", return_value={}), \
                        mock.patch.object(coverage, "base_sets", return_value=(set(), set(), set(), (), ())), \
                        contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
                    try:
                        coverage.main()
                    except SystemExit as error:
                        status = error.code
                return status, out.getvalue()
        self.assertEqual(run()[0], 0)
        for change, message in (
                ({"not_tested": ""}, "Listed in no list: app:c"),
                ({"not_yet_tested": "app:c\ngfx:b\n"}, "Listed in more than one list: app:c"),
                ({"inventory": "app:c\napp:c2\nboot:a\ngfx:b\n", "not_tested": f"app:c*\t1\t{names_check({'app:c'})}\tnot public\n"},
                 "Not-tested rule covers 2 items, not 1: app:c*"),
                ({"inventory": "boot:a\ngfx:b\n"}, "Not-tested rule covers 0 items, not 1: app:c"),
                # Returned to pending by an earlier change, excluded by this one.
                ({"returned": "app:c\tunstable\thttps://github.com/ModAVD/ModAVDDigitalis/actions/runs/123\n"},
                 "Checked before, now excluded from testing: app:c")):
            with self.subTest(change=change):
                status, text = run(**change)
                self.assertEqual(status, 1)
                self.assertIn(message, text)
    def test_derived_items_need_every_case_they_stand_on(self):
        import derived
        key, case = "forward:libc:pthread_kill", "upstream-case:ndk:Signal.PthreadKillTest"
        passed = {"case": "Signal.PthreadKillTest", "gtest": "passed"}
        def verdict(row=None, failed=frozenset(), item=key, root=Path("missing")):
            results = {case: row} if row else {}
            result, = derived.receipts(root, "fixed", results, failed, {item})
            return measurement_error(item, result, set())
        good = {"entry": case, "expected": passed, "actual": passed, "status": "observed"}
        self.assertIsNone(verdict(good))
        for row in (None, dict(good, status="error"), dict(good, actual=dict(passed, gtest="failed")),
                    dict(good, actual={"case": "Signal.PthreadKillTest", "error": "timeout"})):
            with self.subTest(row=row):
                self.assertEqual(verdict(row), f"Value mismatch: {key}")
        self.assertEqual(verdict(good, failed={case}), f"Value mismatch: {key}")
        with tempfile.TemporaryDirectory() as temp:
            report = Path(temp) / derived.HOST_REPORT
            report.parent.mkdir()
            stub = "forward:libbinder_ndk:_Z25AIBinder_toPlatformBinderP8AIBinder"
            name = "Arm64ProxyNoCrash.AIBinderToPlatformBinderReturnsNullSp"
            def host(text, code="0\n"):
                report.with_suffix(".txt").write_text(text)
                report.with_suffix(".exit").write_text(code)
                return verdict(item=stub, root=Path(temp))
            line = f"[       OK ] {name} (0 ms)\n"
            self.assertIsNone(host(line))
            for text, code in (("", "0\n"), (line, "1\n"), (line + line, "0\n"),
                               (f"[  FAILED  ] {name} (0 ms)\n", "0\n"), (f"[ RUN      ] {name}\n", "0\n")):
                with self.subTest(text=text, code=code):
                    self.assertEqual(host(text, code), f"Value mismatch: {stub}")
            report.with_suffix(".exit").unlink()
            self.assertEqual(verdict(item=stub, root=Path(temp)), f"Value mismatch: {stub}")

    def test_d12_guest_cases_count_only_from_their_raw_files(self):
        import d12_oracle, d12_program, d12_receipts, derived
        here = Path(__file__).resolve().parent
        checked = names((here / "checked.txt").read_text(), "checked")
        scenarios = names((here / "device-scenarios.txt").read_text(), "scenarios")
        listed = set().union(*map(d12_receipts.items, d12_receipts.SHARDS))
        self.assertEqual(len(listed), 59)
        self.assertLessEqual(listed, scenarios)
        self.assertEqual({key for key in scenarios if key.startswith("d12:")}, listed - {d12_receipts.FRAME})
        self.assertFalse(any("mutant" in key.lower() for key in listed))
        self.assertLessEqual(listed, checked | names((here / "not-yet-tested.txt").read_text(), "pending"))
        counts = measured_counts(listed)
        self.assertEqual((counts["guest-case"], counts["app-scenarios"], counts["other"]), (58, 1, 0))

        def app(value, name="d12-pixels", code=-1):
            return (f"INSTRUMENTATION_RESULT: case={name}\n"
                    f"INSTRUMENTATION_RESULT: value64={base64.b64encode(value.encode()).decode()}\n"
                    f"INSTRUMENTATION_CODE: {code}\n")
        frame, wrong = d12_oracle.VALUES["pixels"], d12_oracle.MUTANTS["pixels-mutant"]
        xml = ('<testsuites><testsuite><testcase name="{}" status="run" result="completed" classname="D12">{}'
               '</testcase></testsuite></testsuites>')
        good, failed = xml.format("Jumps", ""), xml.format("Jumps", '<failure message="x"/>')
        done = {"status": "observed", "receipt": None}

        def verdict(shard, item, file, text, field, row):
            with tempfile.TemporaryDirectory() as temp:
                out = Path(temp)
                if text is not None:
                    (out / file).write_text(text)
                (out / "receipt.json").write_text(json.dumps({field: {d12_receipts.items(shard)[item]: row}}))
                result, = d12_receipts.receipts(out, shard, {item})
                return result, measurement_error(item, result, set())

        def program(case, code, output, raw=None):
            return ("program", f"d12:program:{case}", f"d12-program-{case}.txt", (output if raw is None else raw) + "\n",
                    "d12_program", {"exit": code, "output": output})

        pixels = ("app", d12_receipts.FRAME, "jni-d12-pixels.txt")
        jumps = ("upstream-ndk", "d12:ndk:D12.Jumps", "d12-D12.Jumps.xml")
        for arguments in ((*pixels, app(frame), "d12_candidates", {"actual": frame}),
                          program("fdsan", 0, d12_program.VALUES["fdsan"]), program("cpu", 0, "cpu=2,2,2"),
                          (*jumps, good, "d12_ndk", done)):
            with self.subTest(right=arguments):
                self.assertIsNone(verdict(*arguments)[1])
        for arguments in ((*pixels, app(wrong), "d12_candidates", {"actual": wrong}),
                          (*pixels, app(wrong), "d12_candidates", {"actual": frame}),
                          (*pixels, app(frame, code=0), "d12_candidates", {"actual": frame}),
                          (*pixels, app(frame, name="d12-pixels-mutant"), "d12_candidates", {"actual": frame}),
                          (*pixels, None, "d12_candidates", {"actual": frame}),
                          (*pixels, app(frame), "d12_candidates", {"error": "lost"}),
                          program("fdsan", 1, d12_program.VALUES["fdsan"]), program("fdsan", 0, "owned=1"),
                          program("fdsan", 0, d12_program.VALUES["fdsan"], raw="owned=1"),
                          program("cpu", 0, "cpu=2,1,2"), program("cpu", 0, "cpu=0,0,0"), program("cpu", 0, ""),
                          (*jumps, failed, "d12_ndk", done), (*jumps, None, "d12_ndk", done),
                          (*jumps, xml.format("Stack", ""), "d12_ndk", done), (*jumps, "<cut", "d12_ndk", done),
                          (*jumps, good, "d12_ndk", {"status": "signal", "receipt": {}})):
            with self.subTest(wrong=arguments):
                self.assertIsNotNone(verdict(*arguments)[1])

        # A function that stands on such a case falls with it, also when the platform was not healthy.
        case, function = "d12:ndk:D12.Jumps", "forward:libc:siglongjmp"
        row = verdict(*jumps, good, "d12_ndk", done)[0]
        bad = verdict(*jumps, failed, "d12_ndk", done)[0]
        for results, environment, message in (({case: row}, set(), None), ({case: bad}, set(), f"Value mismatch: {function}"),
                                              ({}, set(), f"Value mismatch: {function}"),
                                              ({case: row}, {case}, f"Value mismatch: {function}")):
            result, = derived.receipts(Path("missing"), "fixed", results, environment, {function})
            self.assertEqual(measurement_error(function, result, set()), message)

    def test_missing_guest_case_is_an_error_of_the_summary(self):
        declared = {"boot:android17-x86_64", "program:arm64-numeric", "gfx:gles-readback", "d12:program:cpu",
                    "d12:ndk:D12.Jumps"}
        with tempfile.TemporaryDirectory() as temp:
            done, errors, results = collect_receipts(Path(temp), "fixed", declared, None)
        self.assertEqual((done, results), (set(), {}))
        for message in ("Missing receipt shard: app", "Missing receipt shard: program", "Missing receipt shard: upstream-ndk",
                        "Missing guest case receipt: gfx:gles-readback", "Missing guest case receipt: d12:program:cpu",
                        "Missing guest case receipt: d12:ndk:D12.Jumps"):
            self.assertIn(message, errors)

    def test_whole_suite_item_needs_every_active_case(self):
        import derived
        item, names_ = "app:ndk-tests-apk", ["A.One", "A.Two"]
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            shard = root / "android-fixed-upstream-apk"
            shard.mkdir()
            from unittest import mock
            (shard / "upstream-manifest.json").write_text(json.dumps({"cases": {"apk": names_}}))
            rows_ = {f"upstream-case:apk:{name}": {"actual": {"case": name, "gtest": "passed"}, "status": "observed"}
                     for name in names_}
            with mock.patch("upstream.check.active_names", return_value=names_):
                def verdict(results):
                    result, = derived.receipts(root, "fixed", results, set(), {item})
                    return measurement_error(item, result, set())
                self.assertIsNone(verdict(rows_))
                self.assertEqual(verdict({k: v for k, v in rows_.items() if "Two" not in k}),
                                 f"Value mismatch: {item}")

    def test_derived_list_matches_the_sources(self):
        import derived
        bt = Path(__file__).resolve().parents[2] / "src/binary_translation"
        listed = derived.rows()
        derived.verify_sources(bt)
        key = "forward:libc:pthread_kill"
        for change, message in ((dict(listed[key], call="pthread_detach"), "no longer calls pthread_detach"),
                                (dict(listed[key], cases=["Signal.Gone"]), "expected one source file")):
            with self.assertRaisesRegex(ValueError, message):
                derived.verify_sources(bt, {key: change})
        # The D12 cases are in one file, so another case that calls the function is no evidence.
        guest = listed["forward:libc:siglongjmp"]
        for change, message in ((dict(guest, call="pthread_detach"), "no longer calls pthread_detach"),
                                (dict(guest, cases=["D12.StackTop"]), "expected one source file")):
            with self.assertRaisesRegex(ValueError, message):
                derived.verify_sources(bt, {"forward:libc:siglongjmp": change})
        # Both GLES tables must have the row that leads to the tested stub.
        gles = {key: row for key, row in listed.items() if key.endswith(":glGetVkProcAddrNV")}
        self.assertEqual(len(gles), 2)
        table = bt / "android_api/digitalis_extra_proxy/digitalis_extra_libglesv2_trampolines.cc"
        row = '    {"glGetVkProcAddrNV", DoStub_glGetVkProcAddrNV, nullptr},\n'
        v2, v3, end = table.read_text().split(row)
        with tempfile.TemporaryDirectory() as temp:
            copy = Path(temp) / table.name
            def registered(text):
                copy.write_text(text)
                derived.verify_registered(Path(temp), gles)
            registered(row.join((v2, v3, end)))
            other = row.replace("DoStub_glGetVkProcAddrNV", "DoStub_other")
            for text, lib in ((v2 + other + v3 + row + end, "libGLESv2"), (v2 + row + v3 + other + end, "libGLESv3"),
                              (v2 + row + v3 + row.replace("glGet", "glGot") + end, "libGLESv3"),
                              ((v2 + row + v3 + row + end).replace('"libGLESv3.so"', '"libGLESv2.so"'), "libGLESv2")):
                with self.subTest(text=text), self.assertRaisesRegex(ValueError, f"the extra table of {lib} has"):
                    registered(text)
        checked = names((Path(__file__).parent / "checked.txt").read_text(), "checked")
        self.assertLessEqual(derived.keys(), checked)

    def test_explicit_return_with_evidence_only_for_actual_transition(self):
        key = "forward:libc:memcpy"
        url = "https://github.com/ModAVD/ModAVDDigitalis/actions/runs/123/job/456"
        row = f"{key}\tunstable value result\t{url}\n"
        events = returned_rows(row, "fixture")
        self.assertEqual(return_errors({key}, {key}, set(), set(), events, {key}, ()),
                         ({key}, set(), set(), set()))
        approved = return_errors({key}, {key}, set(), set(), events, {key}, ())[0]
        self.assertEqual(monotonic({key}, set(), set(), set(), {key}, set(), approved),
                         (set(), set(), set()))
        self.assertEqual(return_errors({key}, {key}, set(), set(), (), {key}, ())[1], {key})
        # A returned record does not make an active or still-passing test optional.
        for required, pending, declared, done, prior in (
                ({key}, {key}, {key}, set(), {key}),
                ({key}, {key}, set(), {key}, {key}),
                ({key}, set(), set(), set(), {key}),
                (set(), {key}, set(), set(), {key}),
                ({key}, {key}, set(), set(), set())):
            with self.subTest(required=required, declared=declared, done=done):
                self.assertEqual(return_errors(required, pending, declared, done,
                                               events, prior, ())[2], {key})

    def test_return_journal_is_append_only_and_repeat_requires_new_evidence(self):
        key = "jni:int"
        row = f"{key}\tfirst CI problem\thttps://github.com/ModAVD/ModAVDDigitalis/actions/runs/123\n"
        prior = returned_rows(row, "fixture")
        next_row = f"{key}\tnew problem after recheck\thttps://github.com/ModAVD/ModAVDDigitalis/actions/runs/124\n"
        events = returned_rows(row + next_row, "fixture")
        self.assertFalse(any(return_errors({key}, {key}, set(), set(), prior, set(), prior)[1:]))
        self.assertEqual(return_errors({key}, {key}, set(), set(), events, {key}, prior)[0], {key})
        self.assertEqual(return_errors({key}, {key}, set(), set(), prior, {key}, prior)[1], {key})
        deleted = return_errors({key}, {key}, set(), set(), (), set(), prior)
        self.assertEqual(deleted[3], {key})
        edited = returned_rows(row.replace("first CI problem", "changed"), "fixture")
        self.assertEqual(return_errors({key}, {key}, set(), set(), edited, set(), prior)[3], {key})
        for malformed in (row.replace("first CI problem", ""), row.replace("https://", "http://"),
                          row.replace("/actions/runs/123", "/issues/123"), row + row):
            with self.assertRaises(ValueError):
                returned_rows(malformed, "fixture")

    def test_returned_forward_and_resolve_partitions(self):
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        from forwarding import verify_inventory as verify_mock
        from upstream.resolve import verify_inventory as verify_resolve
        # These are artificial names and a fixture CI URL, not real deferrals.
        url = "https://github.com/ModAVD/ModAVDDigitalis/actions/runs/123/job/456"
        for prefix, directory, filename, verify in (
                ("forward:libc:", "mock", "deferred.tsv", verify_mock),
                ("resolve:libc:", "upstream", "resolve-deferred.tsv", verify_resolve)):
            keep, returned = prefix + "keep", prefix + "returned"
            event = f"{returned}\tprior fixture did not measure\t{url}\n"
            with self.subTest(prefix=prefix), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                (root / directory).mkdir()
                path = root / directory / filename
                journal = root / "returned.tsv"
                checked = root / "checked.txt"
                pending = root / "not-yet-tested.txt"
                inventory = root / "inventory.txt"
                (root / "not-tested.tsv").write_text("")
                inventory.write_text(f"{keep}\n{returned}\n")
                advertised = inventory if prefix.startswith("resolve:") else {keep, returned}
                def run(active):
                    return verify(advertised, active, path)
                journal.write_text(event)
                checked.write_text(f"{keep}\n")
                pending.write_text(f"{returned}\n")
                path.write_text(event)
                self.assertEqual(run({keep}), {returned})
                for contents, error in (
                        ("", "source catalog changed"),
                        (event.replace("prior fixture did not measure", ""), "invalid return-to-pending"),
                        (event.replace("prior fixture did not measure", "different reason"), "missing exact"),
                        (event + event, "repeated evidence"),
                        (event + event.replace("/123/", "/124/"), "duplicate deferral")):
                    path.write_text(contents)
                    with self.assertRaisesRegex(ValueError, error):
                        run({keep})
                path.write_text(event)
                journal.write_text("")
                with self.assertRaisesRegex(ValueError, "missing exact"):
                    run({keep})
                journal.write_text(event)
                with self.assertRaisesRegex(ValueError, "pending only"):
                    run({keep, returned})
                pending.write_text("")
                with self.assertRaisesRegex(ValueError, "pending only"):
                    run({keep})
                pending.write_text(f"{returned}\n")
                checked.write_text(f"{keep}\n{returned}\n")
                with self.assertRaisesRegex(ValueError, "pending only"):
                    run({keep})
                # A rechecked item goes back into the active list, but the
                # append-only history of the old deferral is not erased.
                pending.write_text("")
                path.write_text("")
                self.assertEqual(run({keep, returned}), set())
                self.assertEqual(journal.read_text(), event)

    def test_direct_candidates_require_same_library_shared_void_integer_signature(self):
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        from forwarding import direct_rows, source_for_direct, parse_case
        stock = {}
        def add(lib, name, args, result="void"):
            key = f"forward:{lib}:{name}"
            stock[key] = {"entry": key, "test": f"{lib}_{name}", "args": args,
                          "result": result,
                          "expression": f"GetTrampolineFunc<auto({', '.join(args)}) -> {result}>()"}
        for name in ("One", "Two"):
            add("libc", name, ["int32_t", "void*"])
            add("libandroid", name, ["float"])
            add("libandroid", name + "Return", ["int32_t"], "int32_t")
            add("libandroid", name + "Wide", ["uint32_t"]*9)
        add("libm", "Only", ["int32_t", "void*"])
        direct = direct_rows(stock)
        one, two = "mock:direct:libc:One", "mock:direct:libc:Two"
        self.assertEqual(set(direct), {one, two})
        self.assertEqual(direct[one]["peer"], "forward:libc:Two")
        source = source_for_direct(direct[one])
        self.assertIn("GenDirectVoidTrampolineAdaptor", source)
        self.assertIn("TestingRunGeneratedCode", source)
        self.assertIn("binding.direct.wide_mask", source)
        self.assertIn("ASSERT_EQ(2, binding.direct.wide_mask)", source)
        self.assertIn("observed = {Encode(a0), Encode(a1)}", source)
        v0 = "2,2,1,1,1,1,0,0,"
        v1 = "2,2,1,1,1,1,fffffff3,123,"
        wrong = "2,2,1,1,1,1,fffffff3,124,"
        raw = f"C_FORWARD\t{one}\t0\t{v0}\t{v0}\nC_FORWARD\t{one}\t1\t{v1}\t{wrong}\n"
        exp, actual = parse_case(raw, direct[one])
        self.assertNotEqual(exp, actual)
        self.assertEqual(exp[-1][-1], 0x123)
        with self.assertRaises(ValueError):
            parse_case(raw.replace(v1, v1[:-4]), direct[one])

    def test_vulkan_direct_candidates_include_unique_normal_signatures(self):
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        from forwarding import (SIMPLE, direct_rows, direct_return32_rows, vulkan_metadata_source,
                                source_for_direct, source_for_return32, parse_case)
        stock = {}
        def add(lib, name, args, result="void"):
            key = f"forward:{lib}:{name}"
            stock[key] = {"entry": key, "test": f"{lib}_{name}", "args": args,
                          "result": result,
                          "expression": f"GetTrampolineFunc<auto({', '.join(args)}) -> {result}>()"}
        add("libvulkan", "Unique", ["int32_t", "void*"])
        add("libEGL", "Unique", ["int32_t", "void*"])
        add("libvulkan", "UnsignedResult", ["uint32_t", "void*"], "uint32_t")
        add("libvulkan", "SignedResult", ["int64_t"], "int32_t")
        add("libEGL", "OtherResult", ["int64_t"], "int32_t")
        add("libvulkan", "Narrow", ["int16_t"])
        add("libvulkan", "Floating", ["float"])
        add("libvulkan", "TooMany", ["uint32_t"]*9)
        add("libvulkan", "EmptyResult", [], "uint32_t")
        add("libvulkan", "WideResult", ["uint32_t"], "uint64_t")
        self.assertIn("int16_t", SIMPLE)
        voids = direct_rows(stock)
        result32 = direct_return32_rows(stock)
        unique = "mock:direct:libvulkan:Unique"
        unsigned = "mock:direct-return32:libvulkan:UnsignedResult"
        signed = "mock:direct-return32:libvulkan:SignedResult"
        self.assertEqual(set(voids), {unique})
        self.assertTrue(voids[unique]["vulkan_singleton"])
        self.assertNotIn("peer_expression", voids[unique])
        self.assertEqual(set(result32), {unsigned, signed})
        src = source_for_direct(voids[unique])
        self.assertIn("GenDirectVoidTrampolineAdaptor", src)
        self.assertIn("kNumGuestRegs", src)
        self.assertIn("original_sp == state.cpu.sp", src)
        self.assertNotIn("const auto peer", src)
        src = source_for_return32(result32[unsigned])
        self.assertIn("GenDirectReturn32TrampolineAdaptor", src)
        self.assertIn("0xddaabbcc80000013ULL", src)
        self.assertIn("0x80000013ULL", src)
        self.assertIn("state.cpu.x[0]", src)
        self.assertIn("r = 1; r < kNumGuestRegs", src)
        rows = [r for r in stock.values() if r["entry"].startswith("forward:libvulkan:")]
        meta = vulkan_metadata_source(rows)
        self.assertEqual(meta.count("static_assert("), 2*len(rows))
        self.assertIn('.direct.enabled() == true, "forward:libvulkan:Unique void ABI"', meta)
        self.assertIn('.direct_return32.enabled() == true, "forward:libvulkan:SignedResult return32 ABI"', meta)
        self.assertIn('.direct_return32.enabled() == false, "forward:libvulkan:WideResult return32 ABI"', meta)
        first = "2,2,1,1,1,1,12345678,0,0,"
        second = "2,2,1,1,1,1,80000013,12,123,"
        wrong = second.replace("80000013", "ddaabbcc80000013")
        raw = f"C_FORWARD\t{unsigned}\t0\t{first}\t{first}\nC_FORWARD\t{unsigned}\t1\t{second}\t{wrong}\n"
        expected, actual = parse_case(raw, result32[unsigned])
        self.assertNotEqual(expected, actual)
        self.assertEqual(expected[-1][6], 0x80000013)
        self.assertEqual(actual[-1][6], 0xddaabbcc80000013)
        with self.assertRaises(ValueError):
            parse_case(raw.replace(first, first[:-2]), result32[unsigned])

    def test_direct_test_source_changes_only_arm64_dependency(self):
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        from forwarding import add_direct_test_source
        arm64 = ('cc_test_library {\n    name: "libberberis_code_gen_lib_arm64_unit_tests",\n'
                 '    srcs: ["code_gen_lib_test.cc"],\n}\n')
        other = arm64.replace("arm64_unit_tests", "arm_or_arm64_unit_tests")
        original = other + arm64 + other
        changed = add_direct_test_source(original)
        self.assertEqual(changed.count("digitalis_ci_direct_forward_test.cc"), 1)
        self.assertEqual(changed, other + arm64.replace(
            '"code_gen_lib_test.cc"', '"code_gen_lib_test.cc", "digitalis_ci_direct_forward_test.cc"') + other)
        with self.assertRaises(ValueError):
            add_direct_test_source(other)

    def test_forward_fixture_chunks_keep_every_entry_and_bound_each_tu(self):
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        from forwarding import fixture_chunks
        rows = [{"entry": f"forward:lib:{i:03}"} for i in reversed(range(130))]
        direct = [{"entry": f"mock:direct:lib:{i:03}", "kind": "direct"} for i in reversed(range(65))]
        chunks = fixture_chunks(rows + direct)
        self.assertEqual([len(x) for x in chunks], [64, 64, 2])
        self.assertEqual([r["entry"] for chunk in chunks for r in chunk],
                         sorted(r["entry"] for r in rows))
        chunks = fixture_chunks(rows + direct, "direct")
        self.assertEqual([len(x) for x in chunks], [64, 1])
        self.assertEqual([r["entry"] for chunk in chunks for r in chunk],
                         sorted(r["entry"] for r in direct))
        with self.assertRaises(ValueError):
            fixture_chunks(rows, limit=0)

    def test_android_host_build_split_keeps_shipping_and_checks_both_source_trees(self):
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        from host_only_build import (TARGET_BLOCK, HOST_ONLY, EXPECTED_INVOCATIONS,
                                     ORIGINAL_COMPILE, HOST_COMPILE, STATUS_EXIT, host_only_source)
        pinned_shape = ("preamble\n" + TARGET_BLOCK + "\n" +
                        "\n".join(EXPECTED_INVOCATIONS) + "\nrest\n" + STATUS_EXIT + "\n")
        changed = host_only_source(pinned_shape)
        self.assertEqual(changed, pinned_shape.replace(TARGET_BLOCK, HOST_ONLY)
                         .replace(ORIGINAL_COMPILE, HOST_COMPILE))
        self.assertEqual(changed.count(HOST_COMPILE), 1)
        self.assertIn('m -k0 ', HOST_COMPILE)
        self.assertIn(' || status=$?', HOST_COMPILE)
        self.assertTrue(changed.endswith('exit "$status"\n'))
        self.assertIn("build_targets=()", HOST_ONLY)
        self.assertIn("berberis_arm64_host_tests", HOST_ONLY)
        self.assertNotIn("berberis_native_bridge_load_error_tests", HOST_ONLY)
        self.assertNotIn("package_bundle.py", HOST_ONLY)
        for changed in (pinned_shape.replace(TARGET_BLOCK, "changed"),
                        pinned_shape.replace(EXPECTED_INVOCATIONS[1], "changed"),
                        pinned_shape.replace(ORIGINAL_COMPILE, ORIGINAL_COMPILE.replace("|| status=$?", "|| true")),
                        pinned_shape.replace(STATUS_EXIT, "exit 0"),
                        pinned_shape + TARGET_BLOCK):
            with self.assertRaises(ValueError):
                host_only_source(changed)

        root = Path(__file__).resolve().parents[2]
        workflow = (root / ".github/workflows/ci.yml").read_text()
        action = (root / ".github/actions/build-component/action.yml").read_text()
        component = workflow.split("\n  component:\n", 1)[1].split("\n  insn-reference:", 1)[0]
        self.assertIn("host-runner: 'true'", component)
        self.assertIn("modavd-digitalis", component)
        self.assertIn("android-upstream-sources", component)
        self.assertNotIn("android-forward-fixture", component)
        build = workflow.split("\n  android-forwarding-build:\n", 1)[1].split("\n  android-forwarding:", 1)[0]
        self.assertIn("needs: [scripts, insn-protocol, approve-full]", build)
        self.assertIn("if: needs.scripts.outputs.build == 'true'", build)
        self.assertIn("android-mocks-only: 'true'", build)
        self.assertIn("android-forward-fixture", build)
        diagnostics = build.split("      - name: Keep the complete Android forwarding build failure diagnostics", 1)[1]
        diagnostics = diagnostics.split("\n      - name:", 1)[0]
        self.assertIn("if: failure()", diagnostics)
        self.assertIn("android-forward-build-diagnostics", diagnostics)
        self.assertIn("android-forward-build.log", diagnostics)
        host = action.split("    - name: Build only the Android forwarding host test\n", 1)[1]
        host = host.split("\n    - name:", 1)[0]
        self.assertIn("if: inputs.android-mocks-only == 'true'", host)
        self.assertIn("set -euo pipefail", host)
        self.assertIn('2>&1 | tee "$RUNNER_TEMP/android-forward-build.log"', host)
        self.assertIn(".digitalis-sources.json", build)
        self.assertNotIn("modavd-digitalis", build)
        forward = workflow.split("\n  android-forwarding:\n", 1)[1].split("\n  android-summary:", 1)[0]
        self.assertIn("needs: [component, android-forwarding-build]", forward)
        self.assertIn("cmp artifacts/component-sources.json artifacts/sources.json", forward)
        self.assertIn("sha256sum --quiet -c SHA256SUMS", forward)
        self.assertIn("if: always() && steps.verified.outcome == 'success'", forward)
        for step in ("Build", "Run the host tests", "Bundle", "Keep the built hash list", "Pack"):
            section = action.split(f"    - name: {step}\n", 1)[1].split("\n    - name:", 1)[0]
            self.assertIn("if: inputs.android-mocks-only != 'true'", section)
        self.assertIn("scripts/component.py pack", action)
        self.assertIn("host_only_build.py", action)
        self.assertIn('.["android-forwarding-build"].result == "success"', workflow)

    def test_graphics_source_shares_only_exact_library_signatures_and_keeps_each_key(self):
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        from forwarding import (GRAPHICS_LIBS, graphics_fixture_chunks, shared_graphics_source,
                                signature_group, graphics_library)
        self.assertEqual(set(GRAPHICS_LIBS), {"libEGL", "libvulkan", "libGLESv1_CM", "libGLESv2", "libGLESv3"})

        def row(lib, name, args, result="void", kind=None):
            expr = f"GetTrampolineFunc<auto({', '.join(args)}) -> {result}>()"
            prefix = "mock:direct:" if kind == "direct" else "forward:"
            item = {"entry": prefix + lib + ":" + name, "test": lib + "_" + name,
                    "args": args, "result": result, "expression": expr}
            if kind:
                item.update(kind=kind, peer_expression=expr)
            return item

        # Artificial named examples exercising the grouping policy and generated
        # test registrations only; the actual CI catalog derives real names.
        first = row("libGLESv2", "First", ["uint32_t", "void*"])
        second = row("libGLESv2", "Second", ["uint32_t", "void*"])
        other_type = row("libGLESv2", "Signed", ["int32_t", "void*"])
        other_lib = row("libGLESv3", "First", ["uint32_t", "void*"])
        prior = row("libandroid", "Previous", ["uint32_t", "void*"])
        direct_a = row("libEGL", "DirectA", ["uint32_t"], kind="direct")
        direct_b = row("libEGL", "DirectB", ["uint32_t"], kind="direct")
        direct_other_peer = dict(row("libEGL", "DifferentPeer", ["uint32_t"], kind="direct"),
                                 peer_expression="GetTrampolineFunc<auto(int32_t) -> void>()")
        self.assertIsNone(graphics_library(prior))
        self.assertEqual(signature_group(first), signature_group(second))
        self.assertNotEqual(signature_group(first), signature_group(other_type))
        self.assertNotEqual(signature_group(first), signature_group(other_lib))
        self.assertNotEqual(signature_group(direct_a), signature_group(direct_other_peer))
        items = [other_lib, second, prior, other_type, first, direct_b, direct_a, direct_other_peer]
        chunks = graphics_fixture_chunks(items, limit=2)
        self.assertTrue(all(0 < len(c) <= 2 for c in chunks))
        self.assertEqual({r["entry"] for c in chunks for r in c},
                         {r["entry"] for r in (first, second, other_type, other_lib)})
        self.assertEqual(sum(map(len, chunks)), 4)
        src = shared_graphics_source([first, second, other_type, other_lib])
        self.assertEqual(src.count("[[gnu::noinline]] void Run_"), 3)
        self.assertEqual(src.count("TEST(DISABLED_DigitalisForwardMock, "), 4)
        self.assertIn('Run_libGLESv2_First("forward:libGLESv2:First");', src)
        self.assertIn('Run_libGLESv2_First("forward:libGLESv2:Second");', src)
        self.assertIn("GetTrampolineFunc<auto(int32_t, void*) -> void>()", src)
        self.assertEqual(src.count(r"C_FORWARD\t%s\t"), 6)  # two vectors per actual body
        direct_chunks = graphics_fixture_chunks(items, "direct", limit=2)
        self.assertEqual(sum(map(len, direct_chunks)), 3)
        src = shared_graphics_source([direct_a, direct_b, direct_other_peer])
        self.assertEqual(src.count("[[gnu::noinline]] void Run_"), 2)
        self.assertEqual(src.count("TEST(DISABLED_DigitalisForwardMock, "), 3)
        self.assertEqual(src.count("GenDirectVoidTrampolineAdaptor("), 4)
        self.assertIn('Run_libEGL_DirectA("mock:direct:libEGL:DirectB");', src)
        with self.assertRaisesRegex(ValueError, "Duplicate graphics fixture"):
            shared_graphics_source([first, first])
        with self.assertRaisesRegex(ValueError, "Not an ordinary graphics fixture"):
            shared_graphics_source([prior])

    def test_builder_host_link_and_route_receipt_are_separate(self):
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        from forwarding import add_builder_host_link, builder_rows, parse_case
        with tempfile.TemporaryDirectory() as temp:
            top = Path(temp)
            bt = top / "frameworks/libs/binary_translation"
            bt.mkdir(parents=True)
            bp = bt / "Android.bp"
            arm64 = ('cc_test_host {\n    name: "berberis_arm64_host_tests",\n'
                     '    defaults: ["berberis_guest_agnostic_defaults"],\n'
                     '    shared_libs: [\n        "liblog",\n    ],\n}\n')
            other = arm64.replace("berberis_arm64_host_tests", "other_product_module")
            bp.write_text(other + arm64 + other)
            add_builder_host_link(top)
            changed = bp.read_text()
            self.assertTrue(changed.startswith(other))
            self.assertTrue(changed.endswith(other))
            self.assertEqual(changed.count('"libdigitalis_ci_builder_targets",'), 1)
            self.assertEqual(changed.count("-Wl,--wrap=dlopen"), 1)
        constructors = builder_rows()
        self.assertEqual(len(constructors), 16)
        key = "mock:builder:shared_a"
        row = constructors[key]
        correct = "1,1,1,0,0,0,0,0,0,1,"
        wrong = "1,1,1,0,0,1,1,0,0,1,"
        raw = f"C_FORWARD\t{key}\t0\t{correct}\t{correct}\nC_FORWARD\t{key}\t1\t{correct}\t{wrong}\n"
        expected, actual = parse_case(raw, row)
        self.assertNotEqual(expected, actual)
        self.assertEqual(actual[-1][5:7], [1, 1])
        with self.assertRaises(ValueError):
            parse_case(raw.replace(correct, correct[:-2]), row)

        self.assertIn("mock:builder:float_peer", constructors)
        for key in ("mock:builder:vulkan_void", "mock:builder:other_void"):
            self.assertEqual(constructors[key]["result"], "void")
        for key in ("mock:builder:nonvoid_a", "mock:builder:nonvoid_b",
                    "mock:builder:vulkan_return32", "mock:builder:other_return32"):
            self.assertEqual(constructors[key]["result"], "uint32_t" if key.endswith("return32") else "uint64_t")
            words = correct + "1234abcd00000000,"
            raw = f"C_FORWARD\t{key}\t0\t{words}\t{words}\nC_FORWARD\t{key}\t1\t{words}\t{words}\n"
            expected, actual = parse_case(raw, constructors[key])
            self.assertEqual(expected, actual)
            self.assertEqual(actual[0][-1], 0x1234abcd00000000)
            self.assertEqual(len(actual[0]), 11)
            with self.assertRaises(ValueError):
                parse_case(raw.replace(words, correct), constructors[key])
            expected, actual = parse_case(raw.replace(words + "\n", correct + "dead,\n"), constructors[key])
            self.assertNotEqual(expected, actual)

    def test_signed_int64_vectors_distinguish_32bit_sign_extension(self):
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        from forwarding import value
        for index in (0, 7, 40):
            for result in (False, True):
                pair = []
                for vector in (0, 1):
                    _, expected = value("int64_t", index, vector, result)
                    bits = int(expected.removeprefix("0x").removesuffix("ULL"), 16)
                    pair.append(bits)
                    self.assertNotIn(bits >> 32, (0, 0xffffffff))
                    self.assertNotEqual(bool(bits & (1 << 63)), bool(bits & (1 << 31)))
                self.assertEqual(pair, [0x1234567880000010 + index, 0xfedcba9870000010 + index])

    def test_activity_fixture_uses_selected_source_and_exact_public_signature(self):
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        from forwarding import ACTIVITY_ARGS, ACTIVITY_TYPES, activity_rows, activity_source
        with tempfile.TemporaryDirectory() as temp:
            api = Path(temp)
            proxy = api / "libandroid/proxy"
            proxy.mkdir(parents=True)
            rows = []
            source = ["template <>\nstruct GuestAbi::GuestArgumentInfo<ANativeActivity*> : "
                      "GuestAbi::GuestArgumentInfo<void*> {\n"
                      "  using GuestType = berberis::Guest_ANativeActivity*;\n"
                      "  using HostType = ANativeActivity*;\n};\n"]
            metadata = {"symbols": {}, "types": {}}
            reverse = {value: key for key, value in ACTIVITY_TYPES.items()}
            for symbol, args in ACTIVITY_ARGS.items():
                thunk = "DoCustomTrampoline_" + symbol
                rows.append(f'{{"{symbol}", {thunk}, reinterpret_cast<void*>(DoBadThunk)}},')
                source.append(f"void {thunk}(HostCode /* callee */, ProcessState* state) {{\n"
                              "  // Exact fixture marker (actual hosted test uses the source tree).\n"
                              "}\n")
                typename = "func " + symbol
                metadata["symbols"][symbol] = {"type": typename}
                metadata["types"][typename] = {"kind": "function", "return_type": "void",
                    "params": [reverse[arg] for arg in args], "has_variadic_args": False}
            table = proxy / "trampolines_arm64_to_x86_64-inl.h"
            table.write_text("KnownTrampoline kKnownTrampolines[] = {\n" + "\n".join(rows) + "\n};\n")
            (proxy / "libandroid_trampolines.cc").write_text("\n".join(source))
            api_json = proxy / "api_arm64.json"
            api_json.write_text(json.dumps(metadata))
            found = activity_rows(api, {})
            self.assertEqual(len(found), 5)
            compiled = activity_source(list(found.values()))
            self.assertIn("Guest_ANativeActivity guest{}", compiled)
            self.assertIn("guest.host_native_activity = host;", compiled)
            for row in found.values():
                self.assertIn(row["source"], compiled)
                self.assertIn(row["thunk"] + "(nullptr, &state)", compiled)
            self.assertIn("void ANativeActivity_setWindowFormat(ANativeActivity* a0, int32_t a1)", compiled)
            with self.assertRaisesRegex(ValueError, "registration changed"):
                activity_rows(api, {"libandroid": {"ANativeActivity_finish"}})
            metadata["types"]["func ANativeActivity_setWindowFormat"]["params"][-1] = "unsigned int32"
            api_json.write_text(json.dumps(metadata))
            with self.assertRaisesRegex(ValueError, "signature changed"):
                activity_rows(api, {})

    def test_method_counts_are_disjoint_and_actual_only(self):
        done = {"resolve:libc:memcpy", "forward:libc:memcpy", "app:upstream-jni-tests",
                "upstream-case:ndk:Cpp.Exception", "jni:int", "bridge:zygote-pr-hash",
                "boot:android17-x86_64", "program:arm64-numeric", "var:libc:environ",
                "mock:direct:libc:freeaddrinfo", "forward:libandroid:ANativeActivity_finish",
                "mock:builder:shared_a", "mock:direct-return32:libvulkan:vkMapMemory"}
        counts = measured_counts(done)
        self.assertEqual(counts, {"resolver-only": 1, "mock-abi": 1, "direct-adaptor": 1, "direct-return32": 1, "custom-activity": 1, "builder-route": 1, "upstream": 2,
                                  "app-scenarios": 2, "boot-program": 2, "variable-contents": 1, "other": 0})
        self.assertEqual(sum(counts.values()), len(done))

    def test_device_scenario_cannot_disappear(self):
        self.assertEqual(monotonic(set(), set(), set(), set(), set(), {"jni:attach"})[2],
                         {"jni:attach"})

    def test_retirement_requires_actual_removed_item_and_reason(self):
        older = {"old", "remaining"}
        required = {"remaining"}
        self.assertEqual(retirement_errors(required, (), older, ())[0], {"old"})
        retired = retirement_rows("old\tupstream removed symbol\n", "fixture")
        self.assertFalse(any(retirement_errors(required, retired, older, ())))
        self.assertIn("old (retired)", retirement_errors(older, retired, older, ())[2])
        invented = retirement_rows("invented\tno\n", "fixture")
        self.assertEqual(retirement_errors(required, invented, older, ())[2], {"invented (retired)"})
        self.assertEqual(retirement_errors(required, (), required, retired)[4], {"old"})
        with self.assertRaises(ValueError):
            retirement_rows("old\t\n", "fixture")

    def test_restoration_is_an_append_only_real_transition(self):
        prior = retirement_rows("old\tremoved\n", "fixture")
        restored = retirement_rows("old\tremoved\nold\trestored\tupstream restored symbol\n", "fixture")
        self.assertEqual(active_retirements(restored), set())
        self.assertFalse(any(retirement_errors({"old", "remaining"}, restored, {"remaining"}, prior)))
        self.assertEqual(retirement_errors({"old", "remaining"}, prior, {"remaining"}, prior)[1], {"old"})
        self.assertIn("old (restored)", retirement_errors({"remaining"}, restored, {"remaining"}, prior)[2])
        mutated = retirement_rows("old\tchanged\nold\trestored\tupstream restored symbol\n", "fixture")
        self.assertEqual(retirement_errors({"old"}, mutated, set(), prior)[4], {"old"})
        again = retirement_rows(
            "old\tremoved\nold\trestored\treturned\nold\tretired\tremoved again\n", "fixture")
        self.assertFalse(any(retirement_errors(set(), again, {"old"}, again[:2])))
        with self.assertRaises(ValueError):
            retirement_rows("old\trestored\torphan\n", "fixture")
    def test_value_comparison_does_not_conflate_bool_int_or_strings(self):
        self.assertTrue(same_value({"value": 7, "abi": "arm64"}, {"abi": "arm64", "value": 7}))
        self.assertFalse(same_value(True, 1))
        self.assertFalse(same_value("7", 7))

    def test_receipt_missing_shard_and_actual_mismatch(self):
        declared = {"boot:android17-x86_64", "program:arm64-numeric", "jni:int"}
        metadata = {"image": "system-images;android-37.0;google_apis;x86_64",
                    "image_revision": "8", "emulator_revision": "37.3.10",
                    "package_xml_verified_by_installed_list": True}
        def row(entry, expected, actual):
            return {"entry": entry, "expected": expected, "actual": actual, "status": "observed"}
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp)
            boot = path / "android-fixed-boot"
            boot.mkdir()
            (boot / "receipt.json").write_text(json.dumps({
                "shard": "boot", "platform_health": good_health(boot), "gpu_requested": "software", "sdk": metadata, "vectors": [0]*5, "negative_control": "exit 1",
                "results": [row("boot:android17-x86_64", 1, 1),
                            row("program:arm64-numeric", 17, 17)]}))
            done, errors, _ = collect_receipts(path, "fixed", declared, None)
            self.assertEqual(done, declared - {"jni:int"})
            self.assertIn("Missing receipt shard: app", errors)
            app = path / "android-fixed-app"
            app.mkdir()
            (app / "receipt.json").write_text(json.dumps({
                "shard": "app", "platform_health": good_health(app, prior=True), "gpu_requested": "software", "sdk": metadata, "results": [row("jni:int", 91, 92)]}))
            done, errors, _ = collect_receipts(path, "fixed", declared, None)
            self.assertNotIn("jni:int", done)
            self.assertIn("Value mismatch: jni:int", errors)


    def test_platform_requires_raw_feature_and_unchanged_pids(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp)
            health = good_health(path)
            self.assertFalse(health_errors(health, path))
            health["end"]["pids"]["zygote64"] = "33"
            self.assertTrue(any("changed" in e for e in health_errors(health, path)))
            health = good_health(path)
            (path / "emulator.log").write_text("no feature override")
            self.assertTrue(any("override" in e for e in health_errors(health, path)))
            health = good_health(path)
            crash = path / "platform-boot-0-crash-end.txt"
            crash.write_text("123 F libc: Fatal signal 6 in tid 7, pid 1 (surfaceflinger)\n")
            self.assertTrue(any("Platform crash" in e for e in health_errors(health, path)))
            crash.write_text("123 F libc: Fatal signal 6 in tid 7, pid 8 (testapp)\n")
            self.assertFalse(health_errors(health, path))

    def test_pre_snapshot_system_server_failure_is_not_healthy(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp)
            health = good_health(path)
            (path / "platform-boot-0-system-start.txt").write_text(
                "F AndroidRuntime: *** FATAL EXCEPTION IN SYSTEM PROCESS: main\n")
            self.assertTrue(any("Platform crash" in e for e in health_errors(health, path)))
            health = good_health(path)
            (path / "platform-boot-0-system-start.txt").write_text(
                "W Watchdog: *** WATCHDOG KILLING SYSTEM PROCESS\n")
            self.assertTrue(any("Platform crash" in e for e in health_errors(health, path)))
            health = good_health(path)
            (path / "platform-boot-0-system-server-count-start.txt").write_text("2\n")
            self.assertTrue(any("start count" in e for e in health_errors(health, path)))
            health = good_health(path)
            (path / "platform-boot-0-system-server-count-end.txt").unlink()
            self.assertTrue(any("start count" in e for e in health_errors(health, path)))
    def test_override_alone_is_not_effective_and_guest_extension_required(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp)
            health = good_health(path)
            log = path / "emulator.log"
            log.write_text(log.read_text() + "DEBUG | gfxstreamFeature:GlDirectMem = 0\n")
            self.assertTrue(any("gfxstream values" in e for e in health_errors(health, path)))
            health = good_health(path)
            sf = path / "platform-boot-0-surfaceflinger-end.txt"
            sf.write_text(sf.read_text().replace("ANDROID_EMU_read_color_buffer_dma",
                                                 "ANDROID_EMU_read_color_buffer_dma_v2"))
            self.assertTrue(any("guest DMA" in e for e in health_errors(health, path)))

    def test_only_the_expected_main_processes(self):
        self.assertEqual(process_identity(PROCESS_TABLE, ""), (MAIN_PIDS, [], []))

    def test_forked_child_with_parent_and_log_record_is_accepted(self):
        pids, children, extra = process_identity(PROCESS_TABLE + FORK_ROW, FORK_LOG)
        self.assertEqual(extra, [])
        self.assertEqual(pids, MAIN_PIDS)
        self.assertEqual([(row["pid"], row["ppid"]) for row in children], [("2513", "432")])
        self.assertEqual(children[0]["fork_log"] + "\n", FORK_LOG)

    def test_unknown_zygote_candidate_is_rejected(self):
        for name, row, log in (
                ("no fork record", FORK_ROW, ""),
                ("other PID was forked", FORK_ROW, FORK_LOG.replace("2513", "25130")),
                ("logged by another process", FORK_ROW, FORK_LOG.replace("  432   432 ", " 1680  1680 ")),
                ("only the child's own claim", FORK_ROW,
                 "12-28 01:32:00.630  2513  2513 I Zygote  : Process 2513 created for app\n"),
                ("other parent", FORK_ROW.replace("  432 ", "  900 "), FORK_LOG)):
            with self.subTest(name), self.assertRaisesRegex(ProcessIdentityError, "Unknown extra"):
                process_identity(PROCESS_TABLE + row, log)

    def test_second_or_missing_primary_is_rejected(self):
        # Even a fork record cannot turn a second init-owned zygote into a child.
        second = FORK_ROW.replace("  432 ", "    1 ")
        for table in (PROCESS_TABLE + second,
                      PROCESS_TABLE.replace("  432     1 zygote64", "  432   900 zygote64"),
                      PROCESS_TABLE.replace("  651   432 system_server", "  651   900 system_server"),
                      PROCESS_TABLE.replace("  493     1 surfaceflinger", "  493   432 surfaceflinger")):
            with self.subTest(table), self.assertRaises(ProcessIdentityError):
                process_identity(table, FORK_LOG)

    def test_guard_end_snapshot(self):
        restarted = (PROCESS_TABLE.replace("  432     1 ", " 1680     1 ")
                     .replace("  651   432 ", " 1776  1680 "))
        for name, table, log, failure in (
                ("same processes", PROCESS_TABLE, "", None),
                ("proven child", PROCESS_TABLE + FORK_ROW, FORK_LOG, None),
                ("unknown child", PROCESS_TABLE + FORK_ROW, "", "Unknown extra"),
                ("second primary", PROCESS_TABLE + FORK_ROW.replace("  432 ", "    1 "), FORK_LOG,
                 "Missing/ambiguous main"),
                ("main PID changed", restarted, "", "PID/boot changed")):
            with self.subTest(name), tempfile.TemporaryDirectory() as temp:
                path = Path(temp)
                good_health(path)  # supplies the host emulator log
                guard = FakeGuard(path)
                guard.report["start"] = guard.snapshot("start")
                self.assertEqual(guard.capture("start"), [])
                guard.table, guard.log = table, log
                guard.finish()
                errors = health_errors(guard.report, path)
                if failure is None:
                    self.assertEqual((guard.report["status"], errors), ("passed", []))
                else:
                    self.assertEqual(guard.report["status"], "environment-failed")
                    self.assertTrue(any(failure in e for e in guard.report["errors"]))
                    self.assertTrue(errors)

    def test_late_fork_record_is_read_again_but_never_replaced(self):
        other_parent = FORK_ROW.replace("  432 ", "  900 ")
        other_fork = FORK_LOG.replace("2513", "2514")
        for name, row, logs, pauses, passes in (
                ("already there", FORK_ROW, [FORK_LOG], 0, True),
                ("one second late", FORK_ROW, ["", FORK_LOG], 1, True),
                ("three seconds late", FORK_ROW, ["", "", "", FORK_LOG], 3, True),
                ("too late", FORK_ROW, ["", "", "", "", FORK_LOG], 3, False),
                ("only another child", FORK_ROW, [other_fork] * 5, 3, False),
                # Not a child of the primary zygote: no log can explain it.
                ("other parent", other_parent, ["", FORK_LOG], 0, False),
                ("late child and other parent", FORK_ROW + other_parent.replace("2513", "2514"),
                 ["", FORK_LOG], 0, False)):
            with self.subTest(name), tempfile.TemporaryDirectory() as temp:
                path = Path(temp)
                good_health(path)
                guard = FakeGuard(path)
                guard.report["start"] = guard.snapshot("start")
                self.assertEqual(guard.capture("start"), [])
                guard.table, guard.log = PROCESS_TABLE + row, logs[0]
                guard.later_logs = logs[1:]
                # A later process table without the child must not be used.
                guard.recheck_actions = [(PROCESS_TABLE, "12345")]
                guard.finish()
                errors = health_errors(guard.report, path)
                self.assertEqual(guard.elapsed, pauses)
                self.assertIn(row, (path / "platform-boot-0-processes-end.txt").read_text())
                kept = (path / "platform-boot-0-zygote-log-end.txt").read_text()
                self.assertEqual(kept, logs[pauses])
                if passes:
                    self.assertEqual((guard.report["status"], errors), ("passed", []))
                    # The summary judges the kept files again, without the emulator.
                    (path / "platform-boot-0-zygote-log-end.txt").write_text("")
                    self.assertTrue(any("Unknown extra" in e for e in health_errors(guard.report, path)))
                else:
                    self.assertEqual(guard.report["status"], "environment-failed")
                    self.assertTrue(any("Unknown extra" in e for e in guard.report["errors"]))
                    self.assertTrue(errors)

    def test_transient_system_server_must_disappear_with_same_primary_starttime(self):
        changed_pid = PROCESS_TABLE.replace("  651   432 system_server", "  652   432 system_server")
        for name, first, ticks, rechecks, wanted, pauses in (
                ("one transient extra", PROCESS_TABLE + EXTRA_SYSTEM_ROW, "12345",
                 [(PROCESS_TABLE, "12345")], None, 1),
                ("persistent extra", PROCESS_TABLE + EXTRA_SYSTEM_ROW, "12345",
                 [], "did not disappear", 3),
                ("two zygote-owned mains", PROCESS_TABLE + SECOND_MAIN_SYSTEM_ROW, "12345",
                 [(PROCESS_TABLE, "12345")], "ambiguous zygote-owned", 0),
                ("main replaced before end", changed_pid, "12345",
                 [], "PID/boot changed", 0),
                ("main replaced during recheck", PROCESS_TABLE + EXTRA_SYSTEM_ROW, "12345",
                 [(changed_pid, "12345")], "PID/boot changed", 1),
                ("same PID reused before end", PROCESS_TABLE, "54321",
                 [], "starttime changed", 0),
                ("same PID reused during recheck", PROCESS_TABLE + EXTRA_SYSTEM_ROW, "12345",
                 [(PROCESS_TABLE, "54321")], "starttime changed", 1),
                ("unknown zygote even with extra system_server", PROCESS_TABLE + EXTRA_SYSTEM_ROW
                 + FORK_ROW, "12345", [(PROCESS_TABLE, "12345")], "Unknown extra zygote", 3)):
            with self.subTest(name=name), tempfile.TemporaryDirectory() as temp:
                path = Path(temp)
                good_health(path)
                guard = FakeGuard(path)
                guard.report["start"] = guard.snapshot("start")
                self.assertEqual(guard.capture("start"), [])
                guard.table, guard.ticks = first, ticks
                guard.recheck_actions = list(rechecks)
                guard.finish()
                errors = health_errors(guard.report, path)
                self.assertEqual(guard.elapsed, pauses)
                self.assertIn(first.strip(), (path / "platform-boot-0-processes-end.txt").read_text())
                if wanted is None:
                    self.assertEqual((guard.report["status"], errors), ("passed", []))
                    samples = guard.report["process_evidence"]["end"]["samples"]
                    self.assertEqual(len(samples), 2)
                    self.assertEqual(samples[0]["extra_system_servers"][0]["pid"], "3034")
                    self.assertEqual(samples[-1]["extra_system_servers"], [])
                    self.assertEqual(samples[0]["identity"], samples[-1]["identity"])
                    # Replaying the actual first and last raw snapshots, rather
                    # than trusting a clean last claimed value, is mandatory.
                    raw = path / "platform-boot-0-processes-end-recheck-1.txt"
                    raw.write_text(raw.read_text() + EXTRA_SYSTEM_ROW)
                    self.assertTrue(health_errors(guard.report, path))
                    raw.write_text(PROCESS_TABLE)
                    stat = path / "platform-boot-0-system-server-stat-end-recheck-1.txt"
                    stat.write_text(fake_stat("651", "432", "54321"))
                    self.assertTrue(health_errors(guard.report, path))
                    stat.write_text(fake_stat("651", "432"))
                    clock = path / "platform-boot-0-clock-end-recheck-1.txt"
                    clock.write_text((path / "platform-boot-0-clock-end.txt").read_text())
                    samples[1]["clock"] = list(samples[0]["clock"])
                    self.assertTrue(any("at least one second apart" in e for e in
                                        health_errors(guard.report, path)))
                else:
                    self.assertEqual(guard.report["status"], "environment-failed")
                    self.assertTrue(any(wanted in e for e in guard.report["errors"]))
                    self.assertTrue(errors)
                    # A second finally/finish must not turn a red snapshot
                    # into success or overwrite its original raw evidence.
                    before = (path / "platform-boot-0-processes-end.txt").read_text()
                    guard.table, guard.ticks = PROCESS_TABLE, "12345"
                    guard.finish()
                    self.assertEqual((path / "platform-boot-0-processes-end.txt").read_text(), before)
                    self.assertEqual(guard.report["status"], "environment-failed")

    def test_transient_system_server_between_endpoints_has_raw_journal(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp)
            good_health(path)
            guard = FakeGuard(path)
            guard.report["start"] = guard.snapshot("start")
            self.assertEqual(guard.capture("start"), [])
            guard.table = PROCESS_TABLE + EXTRA_SYSTEM_ROW
            guard.recheck_actions = [(PROCESS_TABLE, "12345")]
            self.assertEqual(guard.snapshot(), guard.report["start"])
            guard.finish()
            self.assertEqual((guard.report["status"], health_errors(guard.report, path)), ("passed", []))
            self.assertEqual(len(guard.report["transient_system_servers"]), 1)
            raw = path / "platform-boot-0-processes-observation-0.txt"
            self.assertIn(EXTRA_SYSTEM_ROW, raw.read_text())
            self.assertIn("3034", raw.read_text())
            guard.report["transient_system_servers"] = []
            self.assertTrue(any("observation files differ" in e for e in health_errors(guard.report, path)))

    def test_persistent_extra_during_case_cannot_be_hidden_by_clean_endpoint(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp)
            good_health(path)
            guard = FakeGuard(path)
            guard.report["start"] = guard.snapshot("start")
            self.assertEqual(guard.capture("start"), [])
            guard.table = PROCESS_TABLE + EXTRA_SYSTEM_ROW
            with self.assertRaisesRegex(ProcessIdentityError, "did not disappear"):
                guard.snapshot()
            self.assertEqual(guard.elapsed, 3)
            guard.table = PROCESS_TABLE
            guard.finish()
            self.assertEqual(guard.report["status"], "environment-failed")
            self.assertTrue(health_errors(guard.report, path))

    def test_receipt_must_match_raw_process_evidence(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp)
            health = good_health(path)
            raw = path / "platform-boot-0-processes-end.txt"
            raw.write_text(raw.read_text().replace("430", "431"))
            self.assertTrue(any("parent/starttime" in e for e in health_errors(health, path)))
            raw.unlink()
            self.assertTrue(any("Missing raw process" in e for e in health_errors(health, path)))
    def test_prior_platform_crash_cannot_be_hidden_by_new_boot(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp)
            health = good_health(path, prior=True)
            self.assertFalse(health_errors(health, path, require_prior=True))
            (path / "platform-boot-0-crash-end.txt").write_text(
                "Cmdline: /system/bin/surfaceflinger\n")
            self.assertTrue(any("Platform crash" in e for e in
                                health_errors(health, path, require_prior=True)))
            health = good_health(path)
            self.assertTrue(any("pre-reboot" in e for e in
                                health_errors(health, path, require_prior=True)))
            health = good_health(path, prior=True)
            health["prior_boots"][0]["start"]["boot_id"] = health["start"]["boot_id"]
            health["prior_boots"][0]["end"]["boot_id"] = health["end"]["boot_id"]
            self.assertTrue(any("boot ID" in e for e in
                                health_errors(health, path, require_prior=True)))

    def test_all_key_controls_use_the_real_comparator(self):
        rows = {"one": {"status": "observed", "expected": 7, "actual": 7},
                "two": {"status": "observed", "expected": [False, 1], "actual": [False, 1]}}
        log = io.StringIO()
        with contextlib.redirect_stdout(log):
            verify_negative_controls(rows, set(rows))
        self.assertEqual(log.getvalue().splitlines(), ["Value mismatch: one", "Value mismatch: two"])
        self.assertEqual(measurement_error("one", dict(rows["one"], actual=8), set()), "Value mismatch: one")
        with self.assertRaises(ValueError):
            verify_negative_controls(rows, {"one"})
        with self.assertRaises(ValueError):
            verify_negative_controls(dict(rows, one=dict(rows["one"], actual=8)), set(rows))

    def test_mock_parser_checks_both_actual_vectors(self):
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        from forwarding import parse_case
        row = {"entry": "forward:libm:expf", "args": ["float"], "result": "float"}
        log = ("C_FORWARD\tforward:libm:expf\t0\t1,0,0,\t1,0,0,\n"
               "C_FORWARD\tforward:libm:expf\t1\t1,bfa00000,c1820000,\t1,bfa00000,c1820001,\n")
        expected, actual = parse_case(log, row)
        self.assertNotEqual(expected, actual)
        self.assertEqual(actual[-1][-1], 0xc1820001)
        with self.assertRaises(ValueError):
            parse_case(log.splitlines()[0], row)

    def test_scalar_stack_layout_is_independent_between_register_banks(self):
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        from forwarding import argument_locations, abi_rows, source_for
        self.assertEqual(list(argument_locations(["int64_t"]*9 + ["double", "int8_t"])),
                         [("x", i) for i in range(8)] + [("stack", 0), ("v", 0), ("stack", 1)])
        self.assertEqual(list(argument_locations(["double"]*9 + ["bool", "float"])),
                         [("v", i) for i in range(8)] + [("stack", 0), ("x", 0), ("stack", 1)])
        cases = abi_rows()
        mixed = cases["mock:abi:stack-mixed-narrow"]
        self.assertEqual(list(argument_locations(mixed["args"]))[16:],
                         [("stack", i) for i in range(10)])
        self.assertEqual(mixed["args"][16:],
                         ["int8_t", "float", "uint8_t", "double", "int16_t", "uint16_t",
                          "bool", "int32_t", "float", "void*"])
        source = source_for(mixed)
        self.assertIn("state.cpu.sp = ToGuestAddr(stack);", source)
        self.assertIn("stack[9] = ToGuestAddr(", source)
        self.assertIn("Fake_abi_stack_mixed_narrow", source)

    def test_resolve_checks_nonzero_and_actual_module(self):
        from upstream import resolve
        key = "resolve:libm:powf"
        raw = f"C_RESOLVE\t{key}\t1234\tlibm.so\n"
        self.assertEqual(resolve.parse(raw)[key], resolve.expected(key))
        self.assertNotEqual(resolve.parse(raw.replace("1234", "0"))[key], resolve.expected(key))
        self.assertNotEqual(resolve.parse(raw.replace("libm.so", "libc.so"))[key], resolve.expected(key))
        with self.assertRaises(ValueError):
            resolve.parse(raw + raw)

    def test_variable_contents_and_null_are_compared(self):
        from upstream import resolve
        def raw(key, value, kind=None, module=None):
            wanted = resolve.expected(key)
            text = value if wanted["kind"] == "uuid" or value == "-" else value.encode().hex()
            return f"C_VARIABLE\t{key}\t{module or wanted['module']}\t{kind or wanted['kind']}\t{text}\n"
        for key, other in (("var:libmediandk:AMEDIAFORMAT_KEY_WIDTH", "height"),
                           ("var:libOpenSLES:SL_IID_PLAY", resolve.variables()["var:libOpenSLES:SL_IID_SEEK"]["value"]),
                           (resolve.ENVIRON, "DIGITALIS_ENVIRON_PROBE=other")):
            good = resolve.expected(key)["value"]
            def verdict(text):
                row = {"entry": key, "expected": resolve.expected(key), "actual": resolve.parse(text, {key}).get(key),
                       "status": "observed"}
                return measurement_error(key, row, set())
            with self.subTest(key=key):
                self.assertIsNone(verdict(raw(key, good)))
                for text in (raw(key, other), raw(key, "-"), raw(key, good, module="libc++.so"), ""):
                    self.assertEqual(verdict(text), f"Value mismatch: {key}")
                for text in (raw(key, good) * 2, raw(key, good).replace("C_VARIABLE", "C_RESOLVE"),
                             raw(key, good).replace(":", ".", 1), f"C_VARIABLE\t{key}\n"):
                    with self.assertRaises(ValueError):
                        resolve.parse(text, {key})
        self.assertEqual(resolve.expected("var:libmediandk:AMEDIAFORMAT_KEY_WIDTH")["value"], "width")
        # SLInterfaceID_ is a 32-bit field, three 16-bit fields and six bytes.
        self.assertEqual(resolve.expected("var:libOpenSLES:SL_IID_PLAY")["value"], "c0d90bef" "d7dd" "db11" "49bf" "0002a5d5c51b")

    def test_forwarding_signatures_against_headers_and_platform(self):
        from upstream import signatures as check
        text = ('    {"f", GetTrampolineFunc<auto(void*, auto(*)(void*, int32_t) -> int32_t) -> uint8_t>(), reinterpret_cast<void*>(NULL)},\n'
                '    {"g", GetTrampolineFunc<auto(void) -> void>(), reinterpret_cast<void*>(DoBadThunk)},\n'
                '    {"h", DoCustomTrampoline_h, reinterpret_cast<void*>(DoBadThunk)},\n')
        rows_ = check.table_rows(text)
        self.assertEqual(rows_, {"f": "auto(void*, auto(*)(void*, int32_t) -> int32_t) -> uint8_t", "g": "auto(void) -> void"})
        self.assertEqual(check.classes(rows_["f"]), (["pointer", "pointer"], "uint8"))
        self.assertEqual(check.classes(rows_["g"]), ([], "void"))
        # The compiler's messages, line by line.
        source, owners = check.source(["android/looper.h"], ["X"], rows_)
        lines = {owner: number for number, owner in owners.items()}
        for name in rows_:
            self.assertIn(f"decltype(&::{name})", source.splitlines()[lines[name] - 1])
        def message(owner, reason):
            return f"/tmp/t.cc:{lines[owner]}:15: error: {reason}\n"
        differs = "static assertion failed due to requirement 'a != b': DIFFERS"
        controls = "".join(message(i, differs) for i, (_, _, agrees) in enumerate(check.CONTROLS) if not agrees)
        def verdicts(more=""):
            return check.verdicts(controls + more, "t.cc", owners)
        self.assertEqual(verdicts(), {"f": "same", "g": "same"})
        self.assertEqual(verdicts(message("f", differs)), {"f": "differs", "g": "same"})
        self.assertEqual(verdicts(message("f", "no member named 'f' in the global namespace")),
                         {"f": "not declared", "g": "same"})
        # A name that the compiler replaced by a similar one was not compared, in either order of the messages.
        gone = message("f", "no member named 'f' in the global namespace; did you mean 'g'?")
        for more in (gone + message("f", differs), message("f", differs) + gone, gone + message("f", "anything")):
            self.assertEqual(verdicts(more), {"f": "not declared", "g": "same"})
        for reason in ("reference to overloaded function could not be resolved; did you mean to call it?",
                       differs.replace("DIFFERS", "OTHER")):
            self.assertEqual(verdicts(message("f", reason)), {"f": "cannot compare", "g": "same"})
        self.assertEqual(check.judge("libx", {"f": "s", "g": "s", "h": "s"}, {"f": "same", "g": "not declared", "h": "cannot compare"},
                                     lambda symbol, _: {"g": "no signature", "h": "differs"}[symbol]),
                         ({"f": ("same", "-"), "g": ("not declared", "no signature"), "h": ("cannot compare", "differs")},
                          ["libx: h: s differs from api_arm64.json"]))
        self.assertEqual(verdicts("/ndk/usr/include/x.h:3:1: error: unknown type name 'y'\n"), {"f": "same", "g": "same"})
        right = [i for i, (_, _, agrees) in enumerate(check.CONTROLS) if agrees]
        self.assertEqual({check.CONTROLS[i][0] for i in right}, {"signature_check_control", "signature_check_enum_control"})
        for broken in ("", *(controls + message(i, differs) for i in right), controls + "/tmp/t.cc:2:10: fatal error: 'a.h' file not found\n"):
            with self.assertRaises(ValueError):
                check.verdicts(broken, "t.cc", owners)
        # A known difference is one exact row that still differs, and nothing more.
        row, known = "auto(void*, int32_t) -> void", {("libx", "f"): ("auto(void*, int32_t) -> void", "length")}
        def judged(rows_, found, lib="libx"):
            results, wrong = check.judge(lib, rows_, found, lambda *_: "no signature", known)
            return {symbol: header for symbol, (header, _) in results.items()}, wrong
        self.assertEqual(judged({"f": row, "g": row}, {"f": "differs", "g": "same"}),
                         ({"f": "known difference", "g": "same"}, []))
        self.assertEqual(judged({"g": row}, {"g": "same"}, "liby")[1], [])
        for rows_, found, message_ in (
                ({"f": "auto(void*, int64_t) -> void"}, {"f": "differs"}, "f: auto(void*, int64_t) -> void differs"),
                ({"g": row}, {"g": "same"}, "f: no longer the known difference: no such row"),
                ({"f": row}, {"f": "same"}, "f: no longer the known difference"),
                ({"f": row}, {"f": "not declared"}, "f: no longer the known difference"),
                ({"f": row, "g": row}, {"f": "differs", "g": "differs"}, "g: auto(void*, int32_t) -> void differs")):
            with self.subTest(rows=rows_, found=found):
                self.assertIn(message_, "\n".join(judged(rows_, found)[1]))
        self.assertEqual({key: (check.table_rows((check.API / key[0] / check.TABLE).read_text())[key[1]])
                          for key in check.KNOWN}, {key: row for key, (row, _) in check.KNOWN.items()})
        # The fallback, on the real files: nothing differs, and a changed row does.
        total = unsettled = 0
        for lib in check.LIBS:
            rows_ = check.table_rows((check.API / lib / check.TABLE).read_text())
            api = json.loads((check.API / lib / "proxy/api_arm64.json").read_text())
            total += len(rows_)
            unsettled += sum(check.platform_verdict(api, name, text) == "no signature" for name, text in rows_.items())
            self.assertEqual([name for name, text in rows_.items() if check.platform_verdict(api, name, text) == "differs"], [])
        self.assertEqual((total, unsettled), (3560, 26))
        for changed in ("auto(void*, int32_t) -> void", "auto(int64_t) -> void", "auto(void*) -> int32_t"):
            android = json.loads((check.API / "libandroid/proxy/api_arm64.json").read_text())
            self.assertEqual(check.platform_verdict(android, "AAsset_close", "auto(void*) -> void"), "same")
            self.assertEqual(check.platform_verdict(android, "AAsset_close", changed), "differs")

    def test_every_variable_has_expected_contents(self):
        from upstream import resolve
        here = Path(__file__).resolve().parent
        listed = {key for name in ("checked.txt", "not-yet-tested.txt")
                  for key in names((here / name).read_text(), name) if key.startswith("var:")}
        self.assertEqual(listed, set(resolve.variables()))
        self.assertFalse(resolve.selected() & resolve.candidates())
        # A checked name of these libraries is looked up in the run that must succeed.
        checked = names((here / "checked.txt").read_text(), "checked")
        self.assertEqual(resolve.selected(), {key for key in checked if resolve.KEY.fullmatch(key)})

    def test_candidate_lookups_are_kept_apart_from_required_ones(self):
        from unittest import mock
        from upstream import check, resolve
        required = {"resolve:libm:powf"}
        waiting = {"resolve:libneuralnetworks:a", "resolve:libneuralnetworks:b", "resolve:libvulkan:c",
                   "resolve:libvulkan:d"}
        def run(broken):
            pushed = {}
            def adb(*cmd, timeout=0, log=None):
                if cmd[0] == "push":
                    pushed[cmd[2]] = Path(cmd[1])
                if cmd[1] == "sha256sum":
                    path = pushed[cmd[2]]
                    return ("probe" if path.name == "resolve-probe" else
                            hashlib.sha256(path.read_bytes()).hexdigest()) + "  file\n"
                if cmd[0] != "shell" or not str(cmd[1]).endswith("/resolve-probe"):
                    return ""
                keys = [line.split("\t")[0] for line in pushed[cmd[2]].read_text().splitlines()]
                lines = [f"C_RESOLVE\t{key}\t{'0' if key.endswith(':d') else '10'}\t{cmd[3]}.so\n"
                         for key in keys if key.split(":")[1] == cmd[3]]
                if cmd[3] == broken:
                    (out / log).write_text(lines[0] + "Aborted")
                    raise ValueError("adb shell returned 134")
                return "".join(lines)
            with tempfile.TemporaryDirectory() as temp, contextlib.redirect_stdout(io.StringIO()), \
                    mock.patch.object(check, "checked_artifacts", return_value=(None, {"resolve-probe": "probe"})), \
                    mock.patch.object(check, "restart_adbd"), \
                    mock.patch.object(resolve, "selected", return_value=required), \
                    mock.patch.object(resolve, "candidates", return_value=waiting):
                out = Path(temp)
                values = check.run_resolve(out, out, adb, lambda: 1)
                report = [line.split("\t")[:2] for line in (out / "resolve-candidates.tsv").read_text().splitlines()]
                return values, dict(report)
        values, report = run("libneuralnetworks")
        self.assertEqual(values, {key: resolve.expected(key) for key in required})
        self.assertEqual(report, {"resolve:libneuralnetworks:a": "match", "resolve:libneuralnetworks:b": "missing",
                                  "resolve:libvulkan:c": "match", "resolve:libvulkan:d": "differs"})
        with self.assertRaisesRegex(ValueError, "134"):
            run("libm")

    def test_upstream_requires_actual_case_and_value(self):
        from upstream import check
        complete = b'<testsuites><testsuite><testcase name="F" classname="S" status="run" result="completed"/></testsuite></testsuites>'
        self.assertEqual(check.parse_xml(complete, "S.F"), {"case": "S.F", "gtest": "passed"})
        for bad in (complete.replace(b'result="completed"', b'result="skipped"'),
                    complete.replace(b'name="F"', b'name="Other"'),
                    complete.replace(b'/>', b'><failure/></testcase>')):
            with self.assertRaises(ValueError):
                check.parse_xml(bad, "S.F")
        def encode(data):
            return base64.b64encode(data.encode()).decode()
        raw = ("INSTRUMENTATION_RESULT: case=testReturnInt\n"
               f"INSTRUMENTATION_RESULT: cases64={encode(json.dumps(['testReturnInt']))}\n"
               f"INSTRUMENTATION_RESULT: assertions64={encode(json.dumps([{'expected': 42, 'actual': 41}]))}\n"
               f"INSTRUMENTATION_RESULT: maps64={encode('/libberberis_arm64.so /libberberis_jni_tests.so')}\n"
               "INSTRUMENTATION_CODE: -1\n")
        self.assertEqual(check.parse_jni(raw, "testReturnInt", ["testReturnInt"])["values"], [41])
        self.assertNotEqual(check.parse_jni(raw, "testReturnInt", ["testReturnInt"])["values"], check.JNI_VALUES["testReturnInt"])

    def adb_root(self, *replies, command="root"):
        """Run restart_adbd against scripted adb answers; keep its log."""
        queue, log = list(replies), []

        def adb(*args, timeout=120):
            if args == ("wait-for-device",):
                return ""
            wanted, answer = queue.pop(0)
            self.assertEqual(args[0], wanted)
            if isinstance(answer, Exception):
                raise answer
            return answer

        try:
            restart_adbd(adb, command, log.append, pause=lambda seconds: None)
        finally:
            self.assertEqual(queue, [])
            self.log = log

    def test_adb_root_retries_only_a_dropped_connection(self):
        # The exact text of main run 52248019812.
        closed = ValueError("adb root returned 1: adb: unable to connect for root: closed\n")
        restarted = ("root", "restarting adbd as root\n")
        self.adb_root(("root", closed), restarted, ("shell", "0\n"))
        self.assertEqual(len(self.log), 2)
        self.assertIn("unable to connect for root: closed", self.log[0])
        # The old non-root adbd can still answer once before it restarts.
        self.adb_root(restarted, ("shell", "2000\n"), restarted, ("shell", "0\n"))
        with self.assertRaisesRegex(ValueError, "did not succeed in 5 attempts"):
            self.adb_root(*[("root", closed)] * 5)
        with self.assertRaisesRegex(ValueError, "cannot run as root"):
            self.adb_root(("root", "adbd cannot run as root in production builds\n"), ("shell", "2000\n"))
        with self.assertRaisesRegex(ValueError, "adb root failed"):
            self.adb_root(("root", ValueError("adb root returned 1: error: unknown failure")))

    def test_only_a_lost_connection_is_not_an_adb_failure(self):
        # app_check.py gives this the message of its own adb() for "adb reboot".
        for answer, dropped in (("error: closed\n", True), ("error: device offline\n", True),
                                ("adb: device 'emulator-5560' not found\n", True),
                                ("", False), ("error: unknown failure\n", False),
                                ("error: closed\nerror: insufficient permissions for device\n", False),
                                ("reboot: Operation not permitted\n", False)):
            with self.subTest(answer):
                self.assertEqual(connection_dropped(f"adb reboot returned 1: {answer}"), dropped)

    def test_adb_unroot_retries_only_a_dropped_connection(self):
        closed = ValueError("adb unroot returned 1: adb: unable to connect for unroot: closed\n")
        # The restart can swallow the whole answer, and a repeat finds it already done.
        self.adb_root(("unroot", closed), ("unroot", "adbd not running as root\n"), ("shell", "2000\n"), command="unroot")
        self.adb_root(("unroot", ""), ("shell", "2000\n"), command="unroot")
        self.adb_root(("unroot", "restarting adbd as non root\n"), ("shell", "0\n"),
                      ("unroot", "adbd not running as root\n"), ("shell", "2000\n"), command="unroot")
        with self.assertRaisesRegex(ValueError, "did not succeed in 5 attempts"):
            self.adb_root(*[("unroot", closed)] * 5, command="unroot")
        with self.assertRaisesRegex(ValueError, "adb unroot failed"):
            self.adb_root(("unroot", ValueError("adb unroot returned 1: error: unknown failure")), command="unroot")

    def test_custom_source_exact_callbacks_and_module_partition(self):
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        from custom_forwarding import CALLBACKS, callback_source, verify_callback, add_test_sources
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            proxy = root / "libandroid/proxy"
            proxy.mkdir(parents=True)
            api = {"symbols": {}, "types": {}}
            wrappers = ('typedef int (*ALooper_callbackFunc)(int fd, int events, void* data);\n'
                        'template <typename ResultType, typename... ArgumentType>\n'
                        'ALooper_callbackFunc WrapLooperCallback(GuestType<ResultType (*)(ArgumentType...)> callback) {\n'
                        '  return nullptr;\n}\n')
            table = "const KnownTrampoline kKnownTrampolines[] = {\n"
            for index, (name, spec) in enumerate(CALLBACKS.items()):
                params, result, callback_params, callback_result, _ = spec
                actual = [f"callback{index}*" if p == "callback" else p for p in params]
                api["symbols"][name] = {"type": f"outer{index}"}
                api["types"][f"outer{index}"] = {"kind": "function", "has_variadic_args": False,
                    "params": actual, "return_type": result}
                api["types"][f"callback{index}*"] = {"kind": "pointer", "size": 64,
                    "pointee_type": f"callback{index}"}
                api["types"][f"callback{index}"] = {"kind": "function", "has_variadic_args": False,
                    "params": callback_params, "return_type": callback_result}
                wrappers += (f"void DoCustomTrampoline_{name}(HostCode callee, ProcessState* state) {{\n"
                             f"  FixtureOriginalMarker{index}();\n}}\n")
                table += f'{{"{name}", DoCustomTrampoline_{name}, reinterpret_cast<void*>(DoBadThunk)}},\n'
            (proxy / "libandroid_trampolines.cc").write_text(wrappers)
            (proxy / "trampolines_arm64_to_x86_64-inl.h").write_text(table + "};\n")
            (proxy / "api_arm64.json").write_text(json.dumps(api))
            prepared = callback_source(root, {})
            for index in range(len(CALLBACKS)):
                self.assertIn(f"FixtureOriginalMarker{index}();", prepared)
            self.assertNotIn("// @CALLBACK_WRAPPERS@", prepared)
            self.assertIn("narrow_indices = {1, 2, 3};", prepared)
            self.assertIn("for (size_t i : narrow_indices) state.cpu.x[i] |= 0xddaabbcc00000000ULL;", prepared)
            api["types"]["callback0"]["params"] = ["int32", "void*"]
            with self.assertRaisesRegex(ValueError, "pointee signature"):
                verify_callback(api, next(iter(CALLBACKS)))
            with self.assertRaisesRegex(ValueError, "Unexpected override"):
                callback_source(root, {"libandroid": {next(iter(CALLBACKS))}})

        shipping = ('cc_library_static {\n    name: "libberberis_digitalis_extra_proxy_arm64",\n'
                    '        "camera2ndk_shared_capture_callbacks_test.cc",\n}\n')
        host = ('cc_test_library {\n    name: "libberberis_digitalis_extra_proxy_arm64_unit_tests",\n'
                '        "berberis_test_utils_headers",\n'
                '        "camera2ndk_shared_capture_callbacks_test.cc",\n}\n')
        prepared = add_test_sources(shipping + host)
        self.assertTrue(prepared.startswith(shipping))
        self.assertEqual(prepared.count("digitalis_ci_custom_window_test.cc"), 1)
        self.assertEqual(prepared.count("digitalis_ci_custom_callback_test.cc"), 1)
        self.assertEqual(prepared.count('"jni_headers"'), 1)
        with self.assertRaisesRegex(ValueError, "library changed"):
            add_test_sources(shipping)

    def test_window_fixture_reuses_both_original_chain_entries(self):
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        from custom_forwarding import WINDOWS, window_source
        with tempfile.TemporaryDirectory() as temp:
            top = Path(temp)
            bt, api = top / "translator", top / "native"
            directory = bt / "android_api/digitalis_extra_proxy"
            directory.mkdir(parents=True)
            source = ("struct ANativeWindowBuffer {\n  int32_t stride;\n};\n"
                      "void DoDigitalisANativeWindowLock(HostCode callee, ThreadState* state) {\n"
                      "  FixtureOriginalWindow();\n}\n")
            registrations = ""
            for lib, table in WINDOWS.items():
                source += f'const KnownTrampoline {table}[] = {{\n'
                source += '{"ANativeWindow_lock", DoDigitalisANativeWindowLock, nullptr},\n};\n'
                registrations += (f'REGISTER_DIGITALIS_EXTRA_TRAMPOLINE_OVERRIDES("{lib}.so", {table})\n')
                proxy = api / lib / "proxy"
                proxy.mkdir(parents=True)
                (proxy / "trampolines_arm64_to_x86_64-inl.h").write_text(
                    'const KnownTrampoline kKnownTrampolines[] = {\n'
                    '{"ANativeWindow_lock", GetTrampolineFunc<auto(void*, void*, void*) -> int32_t>(), reinterpret_cast<void*>(NULL)},\n};\n')
                abi = {"symbols": {"ANativeWindow_lock": {"type": "lock"}},
                       "types": {"lock": {"kind": "function", "has_variadic_args": False,
                         "params": ["struct ANativeWindow*", "struct ANativeWindow_Buffer*", "struct ARect*"],
                         "return_type": "int32"}}}
                (proxy / "api_arm64.json").write_text(json.dumps(abi))
            path = directory / "digitalis_extra_libnativewindow_trampolines.cc"
            path.write_text(source + "const KnownTrampoline kDigitalisExtraLibnativewindowTrampolines[] = {};\n" + registrations)
            overrides = {lib: {"ANativeWindow_lock"} for lib in WINDOWS}
            prepared = window_source(api, bt, overrides)
            self.assertIn("FixtureOriginalWindow();", prepared)
            self.assertEqual(prepared.count("GetTrampolineFunc<auto(void*, void*, void*) -> int32_t>()"), 2)
            self.assertNotIn("// @WINDOW_SOURCE@", prepared)
            with self.assertRaisesRegex(ValueError, "Missing reachable window override"):
                window_source(api, bt, {"libandroid": {"ANativeWindow_lock"}})

    def test_normal_dynamic_graphics_receipts_are_independent(self):
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        from dynamic_forwarding import cases, parse_case, selected, WORDS, ENTRY_WORDS, source_prefix, add_test_sources
        plan = cases()
        self.assertEqual(len(plan), 21)
        self.assertEqual(sum(r["vectors"] for r in plan.values()), 42)
        done = set(plan)
        self.assertEqual(measured_counts(done)["dynamic-procedure"], len(done))
        self.assertEqual(measured_counts(done)["other"], 0)
        checked = set((Path(__file__).parent / "checked.txt").read_text().splitlines())
        pending = set((Path(__file__).parent / "not-yet-tested.txt").read_text().splitlines())
        self.assertTrue(selected() <= checked)
        self.assertFalse(selected() & pending)
        for key, spec in plan.items():
            self.assertEqual(ENTRY_WORDS, 6)
            # Synthetic receipt: exact enum and all five status bits before
            # three ordinary result words. A changed kind or missing code
            # must remain a mismatch, even with an otherwise valid receipt.
            padding = "0," * (WORDS - 10)
            first = "9,1,1,4,1,1,1,1,2,3," + padding
            second = "9,1,1,4,1,1,1,a,b,c," + padding
            bad = "9,1,1,4,1,1,1,a,b,d," + padding
            raw = (f"C_DYNAMIC\t{key}\t0\t{first}\t{first}\n"
                   f"C_DYNAMIC\t{key}\t1\t{second}\t{bad}\n"
                   f"[       OK ] {spec['suite']}.{spec['test']} (0 ms)\n")
            expected, actual = parse_case(raw, key)
            self.assertNotEqual(expected, actual)
            self.assertEqual(expected[-1][9], 12)
            self.assertEqual(actual[-1][9], 13)
            for wrong in ("9,1,1,3,0,1,1,a,b,c," + padding,
                          "9,1,1,4,1,1,0,a,b,c," + padding):
                expected, actual = parse_case(raw.replace(bad, wrong), key)
                self.assertNotEqual(expected, actual)
            for malformed in (raw.replace(first, "8,1,1,4,1,1,1,1,2,3," + padding),
                              raw.replace(first, "9,1,1,4,0,1,1,1,2,3," + padding),
                              raw.replace(second, "4,a,b,c,"),
                              raw.replace("\t1\t", "\t0\t"),
                              raw.replace("[       OK ]", "[  FAILED  ]")):
                with self.assertRaises(ValueError):
                    parse_case(malformed, key)

        source = ('namespace berberis {\nvoid ordinary() {}\n'
                  '#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM) && defined(__i386__)\n'
                  'extern "C" void InitProxyLibrary() {}\n#endif\n}')
        out = source_prefix(source, "}")
        self.assertEqual(out, "namespace berberis {\nvoid ordinary() {}\n}\n")
        with self.assertRaises(ValueError):
            source_prefix(source.replace("InitProxyLibrary", "Different"), "}")
        module = ('cc_test_library {\n    name: "libberberis_digitalis_extra_proxy_arm64_unit_tests",\n'
                  '    header_libs: [\n        "berberis_test_utils_headers",\n    ],\n'
                  '    srcs: [\n        "digitalis_ci_custom_window_test.cc",\n    ],\n}\n')
        other = module.replace("libberberis_digitalis_extra_proxy_arm64_unit_tests", "other_module")
        changed = add_test_sources(other + module + other)
        self.assertTrue(changed.startswith(other))
        self.assertTrue(changed.endswith(other))
        self.assertEqual(changed.count('"digitalis_ci_dynamic_vulkan_test.cc"'), 1)
        self.assertEqual(changed.count('"digitalis_ci_dynamic_egl_test.cc"'), 1)
        self.assertEqual(changed.count('"libberberis_android_api_libvulkan_vulkan_xml_headers_arm64_to_x86_64"'), 1)
        workflow = (Path(__file__).resolve().parents[2] / ".github/workflows/ci.yml").read_text()
        self.assertIn("artifacts/dynamic-manifest.json results/dynamic", workflow)
        self.assertIn("mock:builder custom-activity proc remaining-callback aggregate-return "
                      "from-other-cases from-host-test whole-suite var typed-graphics callback-structure itf gfx d12:app d12:program d12:ndk from-guest-case; do", workflow)
        # Both follow-up generators modify the same test-only module; after
        # integration neither may hide the other's source or selected keys.
        from remaining_forwarding import selected as remaining_selected, add_test_sources as add_remaining
        self.assertFalse(selected() & remaining_selected())
        methods = measured_counts(selected() | remaining_selected())
        self.assertEqual(methods["dynamic-procedure"], 21)
        self.assertEqual(methods["ordinary-callback"], 27)
        self.assertEqual(methods["aggregate-return"], 1)
        self.assertEqual(methods["other"], 0)
        integrated = add_remaining(changed)
        self.assertEqual(integrated.count('"digitalis_ci_dynamic_vulkan_test.cc"'), 1)
        self.assertEqual(integrated.count('"digitalis_ci_remaining_aggregate.cc"'), 1)
        self.assertEqual(integrated.count('"libberberis_android_api_libvulkan_vulkan_xml_headers_arm64_to_x86_64"'), 1)


    def test_d12_plan_checks_published_bindings_without_granting_coverage(self):
        sys.path.insert(0,str(Path(__file__).parent/"mock"))
        from remaining_forwarding import (
            attempt_cases, cases, D12_CALLBACKS, NORMAL, normal_rows, normal_source,
            extra_tables, array, cpp_text, TABLE)
        import d12_audio, d12_camera, d12_shared_camera, d12_thermal, d12_heap, d12_env, d12_extended_camera
        from c9_receipts import validate_cpp_sources
        from remaining_forwarding import verify_type
        types={"a":{"kind":"int","size":8,"signed":False},
               "p":{"kind":"pointer","size":64,"pointee_type":"a"},
               "q":{"kind":"const","size":64,"base_type":"p"},
               "wrong":{"kind":"const","size":32,"base_type":"p"},
               "f":{"kind":"function","size":0},
               "pf":{"kind":"pointer","size":64,"pointee_type":"f"},
               "incomplete":{"kind":"incomplete"},
               "qualified-incomplete":{"kind":"const","size":0,"base_type":"incomplete"},
               "opaque-p":{"kind":"pointer","size":64,"pointee_type":"qualified-incomplete"}}
        verify_type({"types":types},"q","void*")
        verify_type({"types":types},"opaque-p","void*")
        for t in ("a","wrong","pf"):
            with self.assertRaises(ValueError):
                verify_type({"types":types},t,"void*")
        root = Path(__file__).resolve().parents[2]/"src"
        bt,api = root/"binary_translation",root/"native_bridge_support/android_api"
        _,overrides=extra_tables(bt)
        self.assertEqual(len(cases()),28)
        self.assertEqual(len(D12_CALLBACKS),79)
        self.assertEqual(len(d12_audio.ALL),36)
        self.assertEqual(len(d12_heap.CASES),3)
        self.assertEqual(len(attempt_cases()),146)
        self.assertTrue(set(cases()).isdisjoint(D12_CALLBACKS | set(d12_audio.ALL) | set(d12_heap.CASES)))
        generated=[d12_camera.source(api,overrides), d12_shared_camera.source(api,bt),
                   d12_thermal.fixture(api,[0xd65f03c0]), d12_heap.source(api),
                   d12_extended_camera.source(api,overrides)]
        # The singleton word checks only translation-unit construction. The host
        # component job compiles and executes the real record-only thermal callback.
        audio_sources=d12_audio.sources(api)
        generated.extend(audio_sources.values())
        maxal_source=(api/"libOpenMAXAL/proxy/maxal_translation.cc").read_text()
        get_body=d12_audio.body(maxal_source,"DoCustomTrampoline_XAObject_GetInterface")
        selected_methods=set(re.findall(r"\b(RegisterXA\w+ItfMethods)\s*\(",get_body))
        definitions=set(re.findall(r"\bvoid\s+(RegisterXA\w+ItfMethods)\s*\(",
                                   audio_sources[d12_audio.SOURCES[1]]))
        self.assertIn("RegisterXAVideoDecoderCapabilitiesItfMethods",selected_methods)
        self.assertTrue(selected_methods<=definitions,sorted(selected_methods-definitions))
        for lib,group in NORMAL.items():
            if not group:
                continue
            table=array(cpp_text(api/lib/TABLE),"KnownTrampoline","kKnownTrampolines")
            abi=json.loads((api/lib/"proxy/api_arm64.json").read_text())
            generated.append(normal_source(normal_rows(table,abi,lib,overrides),lib))
        self.assertEqual(validate_cpp_sources({str(i):text for i,text in enumerate(generated)}),len(generated))
        actual="\n".join(generated)
        for key in D12_CALLBACKS | set(d12_audio.ALL) | set(d12_heap.CASES):
            self.assertIn('"'+key+'"',actual,key)
        self.assertIn("DIGITALIS_D12_DROP_EVENT", actual)
        self.assertIn("DIGITALIS_D12_BAD_DURATION", actual)
        # The two physical camera fields are compared as memory and never called.
        for name in d12_extended_camera.NAMES:
            self.assertIn(f"TEST_F(DISABLED_DigitalisOrdinaryCallback, {name})",generated[4])
            self.assertIn(f"binding.func(AsHostCode(DoThunk_{name}), &state);",generated[4])
        self.assertEqual(generated[4].count("std::memset(&host, v ? 0xa5 : 0x5a, sizeof(host));"),2)
        self.assertNotIn("@",generated[4])
        self.assertIsNone(re.search(r"(?:cb|host)(?:->|\.)onPhysicalCamera",
                                    "\n".join(line for line in generated[4].splitlines() if "offsetof" not in line)))
        self.assertIn("guest.onClientSharedAccessPriorityChanged=",generated[0])
        self.assertEqual(generated[0].count("D12_FIELD"),1)
        field="D12_FIELD\tACameraManager_openSharedCamera\tonClientSharedAccessPriorityChanged\t{}\t{}\n"
        self.assertEqual(d12_camera.shared_field(field.format(0,"wrapped")+field.format(1,"wrapped")),"wrapped")
        for text in ("",field.format(0,"wrapped"),field.format(0,"wrapped")*2,
                     field.format(0,"empty")+field.format(1,"empty"),
                     field.format(0,"empty")+field.format(1,"wrapped"),
                     field.format(0,"other")+field.format(1,"other")):
            with self.subTest(text=text), self.assertRaises(ValueError):
                d12_camera.shared_field(text)
        # The guest closes Java's descriptor with a real system call, and then one of its own.
        descriptor=(Path(__file__).parent/"app/d12_env.cc").read_text()
        self.assertIn("syscall(SYS_close, fd) != 0",descriptor)
        self.assertIn("errno != EBADF",descriptor)
        env=d12_env.source(api)
        self.assertEqual(len(d12_env.cases()),33)
        self.assertIn("env_wrong_receiver",env)
        for name in ("JNI_CreateJavaVM","JNI_GetCreatedJavaVMs"):
            self.assertIn(f"#define {name} D12_{name}",env)
            self.assertIn(f"#undef {name}",env)
            self.assertIn(f"jint D12_{name}(",env)
            self.assertNotIn(f"jint {name}(",env)
        from upstream.d12_ndk import ACTIVE, BIONIC, FILE
        self.assertNotIn("D12.StackTop",BIONIC)
        bionic_source=(Path(__file__).parent/"upstream/d12_bionic.cc").read_text()
        self.assertNotIn("TEST(D12, StackTop)",bionic_source)
        self.assertIn("unsigned nulls;",generated[1])
        self.assertEqual(len(ACTIVE & FILE),31)
        self.assertEqual(FILE-ACTIVE,{"File.Getdents","File.FdPrintf"})

    def test_d12_known_wrong_entries_are_exact(self):
        # Made-up receipts for the parser and the rules only. The real file is
        # checked at the end; nothing here is written to it.
        import copy
        import d12_known, d12_oracle, d12_program
        from upstream import d12_ndk
        run_url = "https://github.com/ModAVD/ModAVDDigitalis/actions/runs/1/job/2"

        def policy(entries):
            return d12_known.read_policy(json.dumps({"schema": 1, "entries": {
                key: {"receipt": receipt, "reason": "example", "evidence": run_url}
                for key, receipt in entries.items()}}), d12_known.candidates())

        # Host GTests, as in the C9 group and the callback run.
        key, test = "forward:libandroid:AAssetManager_fromJava", "DISABLED_Suite.case"

        def log(value, *, vectors=2, end="FAILED", place="a/b/fake.cc:12"):
            lines = [f"[ RUN      ] {test}"]
            for i in range(vectors):
                lines.append(f"C9\t{key}\t{i}\t2,7,8,\t2,7,{value:x},")
                if value != 8:
                    lines += [f"{place}: Failure", "Expected equality of these values:"]
            if end:
                lines.append(f"[{end:>8}  ] {test} (1 ms)")
            return "\n".join(lines) + "\n"

        def host(raw, code):
            return d12_known.host_result(raw, "C9", key, test, 2, code)

        self.assertEqual(host(log(8, end="OK"), 0), ("observed", None))
        status, wrong = host(log(9), 1)
        self.assertEqual(status, "mismatch")
        self.assertEqual(wrong["failures"], ["fake.cc:12", "fake.cc:12"])
        self.assertEqual(wrong["vectors"][1]["differences"], [[2, 8, 9]])
        status, ended = host(log(9, vectors=1, end=""), -11)
        self.assertEqual((status, ended["signal"], len(ended["vectors"])), ("signal", "SIGSEGV", 1))
        for raw, code in ((log(8, end="OK"), 1), (log(9), 0), (log(8), 1), (log(9, end=""), -9),
                          (log(9, end=""), 1), (log(9, end=""), None), ("", -11),
                          (log(9) + log(9), 1), (log(8, vectors=1, end="OK"), 0)):
            with self.subTest(raw=raw, code=code), self.assertRaises(ValueError):
                host(raw, code)

        entries = policy({key: wrong})
        self.assertEqual(d12_known.verdict(key, "mismatch", wrong, entries), "known-wrong")
        self.assertEqual(d12_known.verdict(key, "mismatch", wrong, {}), "mismatch")
        for status, receipt in (host(log(10), 1), host(log(9, place="fake.cc:13"), 1),
                                host(log(8, end="OK"), 0), ("signal", ended)):
            self.assertEqual(d12_known.verdict(key, status, receipt, entries), "known-wrong-changed")

        # App cases.
        good = {name: {"actual": value} for name, value in (d12_oracle.VALUES | d12_oracle.MUTANTS).items()}
        crash_log = ("INSTRUMENTATION_RESULT: shortMsg=Native crash\n"
                     "INSTRUMENTATION_RESULT: longMsg=Native crash: Segmentation fault\nINSTRUMENTATION_CODE: 0\n")
        crash = d12_oracle.failed_result(crash_log, "pfd")
        self.assertEqual(crash["kind"], "crash")
        self.assertIsNone(d12_oracle.failed_result("INSTRUMENTATION_CODE: -1\n", "pfd"))
        self.assertIsNone(d12_oracle.failed_result("", "pfd"))
        # Program cases.
        programs = {"cpu": {"exit": 0, "output": "cpu=2,2,2"}, "lib-mutant": {"exit": 0, "output": "lib=22"},
                    **{name: {"exit": 0, "output": value} for name, value in d12_program.VALUES.items()}}
        # Guest GTests.
        xml = ('<testsuites><testsuite><testcase name="{}" status="run" result="completed" classname="{}">'
               '{}</testcase></testsuite></testsuites>')
        fail = '<failure message="/home/x/d12_bionic.cc:9&#x0A;{}" type=""></failure>'

        def guest(case, code, inner="", text=None):
            group, name = case.split(".")
            text = f"[ RUN      ] {case}\n" if text is None else text
            status, receipt = d12_ndk.measure(case, code, text, lambda: xml.format(name, group, inner).encode())
            return {"status": status, "receipt": receipt}

        guests = {case: guest(case, 0) for case in d12_ndk.ACTIVE}
        guests["D12.Mutant"] = guest("D12.Mutant", 1, fail.format("d12-owned-byte=86"))
        guests["D12.AbortHandlerMutant"] = guest("D12.AbortHandlerMutant", 1, fail.format("d12-abort-status=18944"))
        lost = {"error": "no connection"}
        with contextlib.redirect_stdout(io.StringIO()):
            for module, rows, case, section, bad in (
                    (d12_oracle, good, "pfd", "app", {"actual": "java fd: closed by the guest"}),
                    (d12_oracle, good, "window", "app", {"failed": crash}),
                    (d12_program, programs, "cpu", "program", {"exit": 1, "output": "cpu=2,1,2"}),
                    (d12_program, programs, "fdsan", "program", {"exit": 139, "output": "Segmentation fault"}),
                    (d12_ndk, guests, "D12.Stack", "ndk", guest("D12.Stack", 1, fail.format("not equal"))),
                    (d12_ndk, guests, "File.Pipe", "ndk", guest("File.Pipe", 134))):
                with self.subTest(case=case):
                    name = f"d12:{section}:{case}"
                    self.assertEqual(module.problems(rows, {}), [])
                    broken = {**rows, case: bad}
                    self.assertEqual(len(module.problems(broken, {})), 1)
                    receipt = bad.get("receipt") or module.result(case, bad)[1]
                    entries = policy({name: receipt})
                    self.assertEqual(module.problems(broken, entries), [])
                    # Repaired, changed and unfinished cases are all red.
                    self.assertEqual(len(module.problems(rows, entries)), 1)
                    other = copy.deepcopy(receipt)
                    if other["kind"] == "signal":
                        other.update(exit=135, signal="SIGBUS")
                    else:
                        field = {"value": "actual", "crash": "long", "failure": "messages"}[other["kind"]]
                        other[field] = ["other"] if field == "messages" else "other"
                    self.assertEqual(len(module.problems(broken, policy({name: other}))), 1)
                    unfinished = {"status": "error", **lost} if module is d12_ndk else lost
                    self.assertEqual(len(module.problems({**rows, case: unfinished}, entries)), 1)
                    self.assertTrue(module.problems({k: v for k, v in rows.items() if k != case}, entries))
            for module, rows, mutant in ((d12_oracle, good, "pixels-mutant"), (d12_oracle, good, "asset-mutant"),
                                         (d12_program, programs, "lib-mutant"), (d12_ndk, guests, "D12.Mutant"),
                                         (d12_ndk, guests, "D12.AbortHandlerMutant")):
                self.assertEqual(len(module.problems({**rows, mutant: {"status": "error", **lost}}, {})), 1)
                self.assertTrue(module.problems({"setup": "no fixture"}, {}))
        for case, code, inner, text in (("D12.Stack", 124, "", None), ("D12.Stack", 137, "", None),
                                        ("D12.Stack", 139, "", ""), ("D12.Stack", 1, "", None),
                                        ("D12.Stack", 0, fail.format("x"), None)):
            with self.subTest(case=case, code=code), self.assertRaises(ValueError):
                guest(case, code, inner, text)
        self.assertEqual(guest("D12.Stack", 1, fail.format("x"))["receipt"]["messages"], ["d12_bionic.cc:9\nx"])

        # Only the exit code of the program may be taken out of adb's message.
        def shell(*args, **options):
            raise ValueError(args[1])
        self.assertEqual(d12_program.exit_and_output(shell, "adb shell returned 139: core\ndump"), (139, "core\ndump"))
        with self.assertRaises(ValueError):
            d12_program.exit_and_output(shell, "adb push returned 1: x")

        entry = {"receipt": wrong, "reason": "example", "evidence": run_url}
        for name, change in ((key, {"reason": " "}), (key, {"evidence": "https://example.com/1"}),
                             (key, {"receipt": {**wrong, "failures": []}}),
                             (key, {"receipt": {**wrong, "kind": "value"}}),
                             (key, {"receipt": {**ended, "signal": "SIGKILL"}}),
                             ("forward:libandroid:*", {}), ("d12:ndk:D12.Mutant", {}),
                             ("d12:app:pixels-mutant", {}), ("d12:program:lib-mutant", {})):
            with self.subTest(name=name, change=change), self.assertRaises(ValueError):
                d12_known.read_policy(json.dumps({"schema": 1, "entries": {name: {**entry, **change}}}),
                                      d12_known.candidates())
        with self.assertRaises(ValueError):
            d12_known.read_policy('{"schema":1,"entries":{},"entries":{}}', d12_known.candidates())
        actual, digest = d12_known.load()
        self.assertIsInstance(actual, dict)
        self.assertRegex(digest, r"^[0-9a-f]{64}$")

    def test_d12_host_cases_count_only_from_their_raw_output(self):
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        import remaining_forwarding as remaining
        from remaining_forwarding import FILES, WORDS, attempt_cases, d12_audio, d12_camera, d12_heap
        plan = attempt_cases()
        callback = "forward:libcamera2ndk:ACameraDevice_createCaptureSession"
        shared, table = d12_camera.SHARED_KEY, "itf:libOpenSLES:SLPlay::GetDuration"
        heap, older = next(iter(d12_heap.CASES)), "forward:libaaudio:AAudioStreamBuilder_setDataCallback"
        self.assertIn(table, d12_audio.ALL)
        keys = {callback, shared, table, heap, older}

        def raw(key, value=7, field="wrapped", null=True):
            spec = plan[key]
            name = f"{spec['suite']}.{spec['test']}"
            encode = lambda word: f"2,1,{word:x}," + "0," * (WORDS - 3)
            lines = [f"[ RUN      ] {name}"]
            for i in (0, 1):
                lines.append(f"C_REMAIN\t{key}\t{i}\t{encode(7)}\t{encode(value)}")
                if value != 7:
                    lines.append("a/fake.cc:12: Failure")
                if key == shared:
                    lines.append(f"D12_FIELD\t{spec['test']}\t{d12_camera.SHARED_FIELD}\t{i}\t{field}")
            if null and key != heap:
                lines.append(f"D12_NULL {spec['test']} 1")
            lines.append(f"[{'OK' if value == 7 else 'FAILED':>8}  ] {name} (1 ms)")
            return "\n".join(lines) + "\n"

        def verdicts(accepted=keys, drop=None, exits=None, **changed):
            with tempfile.TemporaryDirectory() as temp:
                out = Path(temp)
                (out / "manifest.json").write_text(json.dumps(
                    {"cases": plan, "fixture_sha256": dict.fromkeys(FILES, "0" * 64)}))
                (out / "statuses.json").write_text(json.dumps(dict.fromkeys(remaining.cases(), "observed")))
                rows_ = {}
                for key in keys:
                    text = raw(key, **changed.get("texts", {}).get(key, {}))
                    if key != drop:
                        (out / f"{plan[key]['suite']}.{plan[key]['test']}.txt").write_text(text)
                    if key != older:
                        rows_[key] = {"exit": 0, "status": "observed", "verdict": "observed", **(exits or {}).get(key, {})}
                (out / "d12-results.json").write_text(json.dumps({"known_wrong_sha256": "", "rows": rows_}))
                return {row["entry"]: measurement_error(row["entry"], row, set())
                        for row in remaining.receipts(out, accepted)}

        self.assertEqual(verdicts(), dict.fromkeys(keys))
        self.assertEqual(verdicts(accepted={table}), {table: None})
        for key in (callback, shared, table, heap):
            for change in ({"drop": key}, {"texts": {key: {"value": 8}}}, {"exits": {key: {"exit": 1}}},
                           {"exits": {key: {"exit": -11}}}, {"exits": {key: {"status": "mismatch"}}},
                           {"exits": {key: {"verdict": "known-wrong"}}}):
                with self.subTest(key=key, change=change):
                    found = verdicts(**change)
                    self.assertTrue(found.pop(key).startswith("Unverified: "))
                    self.assertEqual(found, dict.fromkeys(keys - {key}))
        self.assertIsNotNone(verdicts(texts={shared: {"field": "empty"}})[shared])
        self.assertIsNotNone(verdicts(texts={callback: {"null": False}})[callback])

    def test_interface_methods_are_the_listed_ones_and_generated_from_the_product(self):
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        import custom_forwarding, d12_audio, d12_known, itf_forwarding, remaining_forwarding
        from c9_receipts import validate_cpp_sources
        found = itf_forwarding.all_interfaces()
        plan = itf_forwarding.cases(found)
        here = Path(__file__).parent
        listed = {key for name in ("not-yet-tested.txt", "checked.txt")
                  for key in names((here / name).read_text(), name) if key.startswith("itf:")}
        self.assertEqual(set(plan), listed - set(d12_audio.ALL))
        self.assertEqual([sum(key.startswith(f"itf:{lib}:") for key in plan) for lib in itf_forwarding.LIBS],
                         [167, 62])
        self.assertEqual(len({(spec["suite"], spec["test"]) for spec in plan.values()}), 229)
        self.assertLessEqual(set(plan), d12_known.candidates())
        self.assertFalse(set(plan) & (set(remaining_forwarding.attempt_cases()) | set(custom_forwarding.cases())))
        files = itf_forwarding.sources(found, itf_forwarding.API, itf_forwarding.BT)
        self.assertEqual(sorted(files), sorted(itf_forwarding.FILES))
        self.assertEqual(validate_cpp_sources(files), 3)
        text = "\n".join(files.values())
        self.assertNotIn("DEFINE_INIT_PROXY_LIBRARY", text)
        self.assertNotIn('#include "trampolines_arm64_to_x86_64-inl.h"', text)
        for key, spec in plan.items():
            self.assertEqual(text.count(f'"{key}"'), 1, key)
            self.assertEqual(text.count(f"TEST_F({spec['suite']}, {spec['test']})"), 1, key)
        # Each method of every table has a host function with a number of its own.
        numbers = re.findall(r"\.table\.\w+ = &Itf\w+<(\d+), ", text)
        self.assertEqual(len(numbers), len(set(numbers)))
        self.assertEqual(len(numbers) + 2, sum(len(row["methods"]) for rows_ in found.values() for row in rows_))
        # The product files are compiled as they are, except for the library entry point.
        for lib in itf_forwarding.LIBS:
            override = itf_forwarding.product_texts(lib, itf_forwarding.API, itf_forwarding.BT)[1]
            self.assertIn(override, files[itf_forwarding.LIBS[lib]["out"]])
        blueprint = (itf_forwarding.BT / "android_api/digitalis_extra_proxy/Android.bp").read_text()
        module = remaining_forwarding.add_test_sources(custom_forwarding.add_test_sources(blueprint))
        module = itf_forwarding.add_test_sources(module)
        for name in itf_forwarding.FILES[1:]:
            self.assertEqual(module.count(f'"{name}"'), 1)
        with self.assertRaises(ValueError):
            itf_forwarding.add_test_sources(custom_forwarding.add_test_sources(blueprint))

        # The tables of the headers and the registrations must be the same.
        lib, rows_ = next(iter(found.items()))
        header = "".join(
            f"struct {row['itf']}_;\nstruct {row['itf']}_ {{\n" + "".join(
                f"  SLresult (*{method}) (\n    {row['itf']} self, /* in; */\n    SLuint32 *value\n  );\n"
                for _, _, method in row["methods"]) + "};\n" for row in rows_)
        declared = itf_forwarding.signatures(lib, rows_, [header])
        self.assertEqual(declared["itf:libOpenSLES:SLSeek::SetLoop"], "SLSeekItf self, SLuint32 *value")
        self.assertEqual(len(declared), sum(len(row["methods"]) for row in rows_))
        for old, new in (("(*SetLoop)", "(*SetLoops)"), ("struct SLSeekItf_ {\n", "struct SLSeekItf_ {\n  int a;\n"),
                         ("struct SLSeekItf_ {", "struct SLOtherItf_ {"),
                         ("struct SLSeekItf_ {\n", "struct SLSeekItf_ {\n  void (*Added) (SLSeekItf self);\n")):
            with self.subTest(new=new), self.assertRaises(ValueError):
                self.assertIn(old, header)
                itf_forwarding.signatures(lib, rows_, [header.replace(old, new)])

    def test_interface_method_results_count_only_from_their_raw_output(self):
        # Made-up output for the parser and the gates. No binary runs here.
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        import d12_known, itf_forwarding
        from unittest import mock
        plan = itf_forwarding.cases()
        good = [7, 1, 0x80000009, 0x1000, 0xffffffffffff92a5, 0xffffffffffff93a6, 5, 6, 7, 8, 9, 10, 0]

        def changed(control, vector):
            _, _, words = itf_forwarding.CONTROLS[control]
            return [word ^ (words[i] or 0x30 + vector) if i in words else word for i, word in enumerate(good)]

        def raw(key, actual=None, vectors=(0, 1)):
            spec = plan[key]
            name = f"{spec['suite']}.{spec['test']}"
            encode = lambda words: "".join(f"{word:x}," for word in words)
            lines, failed = [f"[ RUN      ] {name}"], False
            for i in vectors:
                got = actual(i) if actual else good
                lines.append(f"C_ITF\t{key}\t{i}\t{encode(good)}\t{encode(got)}")
                if got != good:
                    failed = True
                    lines.append("a/digitalis_ci_itf_common.h:12: Failure")
            lines.append(f"[{'FAILED' if failed else 'OK':>8}  ] {name} (1 ms)")
            return int(failed), "\n".join(lines) + "\n"

        # A control counts only if exactly the planned words changed in both vectors.
        for name, (key, _, words) in itf_forwarding.CONTROLS.items():
            with self.subTest(control=name):
                def problem(actual=None, vectors=(0, 1)):
                    code, text = raw(key, actual, vectors)
                    return itf_forwarding.control_problem(
                        name, *itf_forwarding.measure(text, key, plan[key], code))
                self.assertIsNone(problem(lambda i: changed(name, i)))
                self.assertIsNotNone(problem())
                self.assertIsNotNone(problem(lambda i: changed(name, i) if i else good))
                self.assertIsNotNone(problem(lambda i: [*changed(name, i)[:-1], 1]))
                self.assertIsNotNone(problem(lambda i: changed(name, i)[:-1]))
                self.assertIsNotNone(problem(lambda i: changed(name, i), vectors=(0,)))
                if None not in words.values():
                    first = next(iter(words))
                    self.assertIsNotNone(problem(
                        lambda i: [word ^ (2 if j == first else 0) for j, word in enumerate(changed(name, i))]))

        wrong = "itf:libOpenSLES:SLSeek::GetLoop"

        def job(broken=(), controls=True, entries=None):
            def execute(root, spec, log, control=None):
                key = next(key for key, value in plan.items() if value == spec)
                actual = None
                if control:
                    name = next(name for name, row in itf_forwarding.CONTROLS.items() if row[1] == control)
                    actual = (lambda i: changed(name, i)) if controls else None
                elif key in broken:
                    actual = lambda i: [*good[:-1], 3]
                code, text = raw(key, actual)
                log.write_text(text)
                return code, text
            with tempfile.TemporaryDirectory() as temp, contextlib.redirect_stdout(io.StringIO()), \
                    mock.patch.object(itf_forwarding, "execute", execute), \
                    mock.patch.object(d12_known, "load", return_value=(entries or {}, "")):
                out = Path(temp)
                manifest = out / "plan.json"
                manifest.write_text(json.dumps({
                    "cases": plan, "fixture_sha256": dict.fromkeys(itf_forwarding.FILES, "0" * 64),
                    "signatures": dict.fromkeys(plan, "")}))
                failed = itf_forwarding.run(out, manifest, out / "itf")
                results = {row["entry"]: measurement_error(row["entry"], row, set())
                           for row in itf_forwarding.receipts(out / "itf", set(plan))}
                self.assertEqual(itf_forwarding.receipts(out / "itf", set()), [])
                text = next((out / "itf").glob("*SLSeek_SetLoop.txt"))
                text.write_text(text.read_text().replace(" OK  ]", " NO  ]"))
                lost = [row["status"] for row in itf_forwarding.receipts(
                    out / "itf", {"itf:libOpenSLES:SLSeek::SetLoop"})]
                self.assertEqual(lost, ["error"])
                return failed, results

        self.assertEqual(job(), (False, dict.fromkeys(plan)))
        self.assertTrue(job(controls=False)[0])
        failed, results = job(broken={wrong})
        self.assertTrue(failed)
        self.assertTrue(results.pop(wrong).startswith("Unverified: "))
        self.assertEqual(results, dict.fromkeys(set(plan) - {wrong}))
        # A registered known error lets the job pass and never counts as tested.
        code, text = raw(wrong, lambda i: [*good[:-1], 3])
        receipt = itf_forwarding.measure(text, wrong, plan[wrong], code)[1]
        failed, results = job(broken={wrong}, entries={wrong: {"receipt": receipt}})
        self.assertFalse(failed)
        self.assertTrue(results[wrong].startswith("Unverified: "))
        self.assertTrue(job(entries={wrong: {"receipt": receipt}})[0])

    def test_d12_known_wrong_jni_case_reaches_the_c9_gate(self):
        import d12_known
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        import c9_receipts, d12_env
        from unittest import mock
        key, spec = next(iter(d12_env.cases().items()))
        plan = {"cases": {key: spec}, "negative": {}}

        def text(value, end):
            lines = [f"[ RUN      ] {spec['test']}"]
            for i in range(2):
                lines.append(f"C9\t{key}\t{i}\t2,7,8,\t2,7,{value:x},")
                if value != 8:
                    lines.append("fake.cc:3: Failure")
            return "\n".join([*lines, f"[{end:>8}  ] {spec['test']} (1 ms)"]) + "\n"

        with tempfile.TemporaryDirectory() as tmp, contextlib.redirect_stdout(io.StringIO()):
            out = Path(tmp)
            log = out / (spec["test"] + ".txt")
            log.write_text(text(9, "FAILED"))
            _, receipt = d12_known.host_result(log.read_text(), "C9", key, spec["test"], 2, 1)
            entries = {key: {"receipt": receipt, "reason": "example", "evidence": "example"}}

            def verdict(code):
                return c9_receipts.d12_verdicts(out, plan, {key: {"entry": key, "exit": code}})[key]
            self.assertEqual(verdict(1), "mismatch")
            with mock.patch.object(d12_known, "load", return_value=(entries, "")):
                self.assertEqual(verdict(1), "known-wrong")
                self.assertEqual(verdict(None), "error")
                log.write_text(text(10, "FAILED"))
                self.assertEqual(verdict(1), "known-wrong-changed")
                log.write_text(text(8, "OK"))
                self.assertEqual(verdict(0), "known-wrong-changed")
            self.assertEqual(verdict(0), "observed")
            # C9's own cases never use the file.
            self.assertEqual(c9_receipts.d12_verdicts(out, {"cases": {"jnienv:GetVersion": spec}}, {}), {})

    def test_c9_candidate_inventory_and_actual_receipt_policy(self):
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        from c9_jni import cases as jni_cases, generated, verify_source
        from c9_procs import (catalog, cases as proc_cases, GROUPS, group_rows, fnsig,
                             width_control_candidate, control_rows, negative_specs, register_options,
                             bounded_rules, boolean_return, BOUNDED, verify_registry_sources)
        from c9_receipts import parse, negative_ok
        from dynamic_forwarding import verify_sources

        # The source repository now holds the actual two complete trees.
        # Check the ordinary declarations/registrations against this checkout
        # on the scripts job, without waiting for a full AOSP compile.
        root = Path(__file__).resolve().parents[2]
        bt = root / "src/binary_translation"
        api = root / "src/native_bridge_support/android_api"
        verify_source(bt)
        verify_registry_sources(api, bt)
        verify_sources(api, bt)
        action = (root / ".github/actions/build-component/action.yml").read_text()
        install = action.index('scripts/component.py apply "$DIGITALIS_WORK/aosp"')
        for script in ("c9_jni.py", "c9_procs.py"):
            self.assertLess(install, action.index("tests/android/mock/" + script))
        jni = jni_cases()
        self.assertEqual(len(jni), 300)
        self.assertEqual(sum(k.startswith("forward:") for k in jni), 66)
        self.assertEqual(sum(k.startswith("jnienv:") for k in jni), 229)
        self.assertEqual(sum(k.startswith("javavm:") for k in jni), 5)
        source = generated()
        self.assertEqual(source.count("static_assert(offsetof(JNINativeInterface,"),229)
        self.assertIn("WrapGuestJNIFunction",source)
        self.assertIn("VaFixture fixture",source)
        self.assertIn("MakeJavaArgs",source)
        self.assertIn("negative_wrong_slot",source)
        rows = catalog()
        self.assertEqual(len(rows),4202)
        groups=[set(proc_cases(group)) for group in GROUPS]
        self.assertEqual([len(g) for g in groups],[1722,1722,231])
        self.assertEqual(len(set().union(*groups)),3675)
        self.assertEqual(set().union(*groups),{k for k,v in rows.items() if v["category"]=="ordinary"})
        self.assertEqual(len(BOUNDED),45)
        self.assertEqual(bounded_rules(rows["proc:vulkan:vkFreeCommandBuffers"]),{2:"Count"})
        self.assertEqual(bounded_rules(rows["proc:vulkan:vkCmdSetSampleMaskEXT"]),{1:"SampleCount"})
        self.assertEqual(bounded_rules(rows["proc:vulkan:vkGetQueryPoolResults"]),
                         {3:"SmallCount",4:"Bytes",6:"Stride"})
        self.assertEqual(bounded_rules(rows["proc:egl:glColor4i"]),{})
        self.assertEqual(bounded_rules(rows["proc:egl:glGetPointerv"]),{0:"PointerQuery"})
        self.assertFalse(boolean_return(rows["proc:egl:glGetStageIndexNV"]))
        self.assertEqual(max(len(r["args"]) for r in rows.values() if r["category"]=="ordinary"),17)
        for group in GROUPS:
            self.assertTrue(any(width_control_candidate(row) for row in group_rows(group)))
            self.assertTrue(all(fnsig(row) for row in group_rows(group)))
            control=[row for row in control_rows(group) if row[0]=="SwapIntegers"]
            self.assertEqual(len(control),1)
            _,row,_,slots=control[0]
            self.assertEqual(slots[1]-slots[0],3)
            self.assertEqual(row["args"][slots[0]],row["args"][slots[1]])
            self.assertEqual(negative_specs(group)[f"negative:{group}_SwapIntegers"]["slots"],list(slots))
            self.assertTrue(register_options(row,slots).endswith(f",{slots[0]},{slots[1]}"))
        self.assertFalse(any("DebugMessageCallback" in k for k in set().union(*groups)))
        key="proc:egl:glUniform1i"
        spec={"test":"DISABLED_DigitalisC9Egl0.glUniform1i","vectors":2,"lookup":True}
        def log(e,a,*,failed=False):
            def enc(words): return "".join(f"{word:x}," for word in words)
            status="FAILED" if failed else "OK"
            return ("".join(f"C9\t{key}\t{i}\t{enc(e)}\t{enc(a)}\n" for i in (0,1))
                    + f"[  {status}  ] {spec['test']} (1 ms)\n")
        good=[13,1,1,0,9,1,1,0,1,4,1,1,18,0x100000008]
        row=parse(log(good,good),key,spec,0)
        self.assertEqual(row["status"],"observed")
        wrong=good.copy();wrong[4]=10;wrong[12]=19
        row=parse(log(good,wrong,failed=True),key,spec,1)
        self.assertTrue(negative_ok(row,{"fault":"Identity"}))
        wrong[13]=0
        self.assertFalse(negative_ok(parse(log(good,wrong,failed=True),key,spec,1),{"fault":"Identity"}))
        narrowed=good.copy();narrowed[13]=8
        self.assertTrue(negative_ok(parse(log(good,narrowed,failed=True),key,spec,1),{"fault":"Width"}))
        dropped=good[:-1];dropped[0]-=1
        self.assertTrue(negative_ok(parse(log(good,dropped,failed=True),key,spec,1),{"fault":"DropArg"}))
        raised=good+[0x9abc];raised[0]+=1
        self.assertTrue(negative_ok(parse(log(good,raised,failed=True),key,spec,1),{"fault":"ExtraArg"}))
        # Actual GTest controls swap two same-type guest inputs before
        # invocation. The parser must recognize only that exact difference.
        swap_ref=good[:-1]+[0xffffffff9edcba98,0xffffffff9edcba99,0xffffffff9edcba9a,0xffffffff9edcba9b]
        swap_ref[0]=len(swap_ref)-1
        swap_bad=swap_ref.copy()
        swap_bad[13],swap_bad[16]=swap_bad[16],swap_bad[13]
        swap_spec={"fault":"SwapIntegers","slots":[0,3]}
        self.assertTrue(negative_ok(parse(log(swap_ref,swap_bad,failed=True),key,spec,1),swap_spec))
        not_swap=swap_bad.copy();not_swap[14]^=1
        self.assertFalse(negative_ok(parse(log(swap_ref,not_swap,failed=True),key,spec,1),swap_spec))
        self.assertFalse(negative_ok(parse(log(swap_ref,swap_bad,failed=True),key,spec,1),
                                     {"fault":"SwapIntegers","slots":[0,2]}))
        same=swap_ref.copy();same[16]=same[13]
        self.assertFalse(negative_ok({"status":"mismatch","expected":[same,same],"actual":[same,same]},swap_spec))
        with self.assertRaises(ValueError): parse(log(swap_ref,swap_bad),key,spec,0)
        raw=log(good,good)
        with self.assertRaises(ValueError): parse(raw.split("\n",1)[1],key,spec,0)
        with self.assertRaises(ValueError): parse(raw+raw.splitlines()[0]+"\n",key,spec,0)
        with self.assertRaises(ValueError): parse(raw.replace("C9\t"+key+"\t1","C9\tother\t1"),key,spec,0)
        unsupported=(f"C9_UNSUPPORTED\t{key}\t0\t0\t0\nC9_UNSUPPORTED\t{key}\t1\t0\t0\n"
                     f"[  OK  ] {spec['test']} (1 ms)\n")
        self.assertEqual(parse(unsupported,key,spec,0)["status"],"unsupported")
        with self.assertRaises(ValueError): parse(unsupported+raw,key,spec,0)
        with self.assertRaises(ValueError): parse(unsupported,key,spec,1)

    def test_extra_forwards_use_the_product_rows_and_real_signatures(self):
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        from unittest import mock
        import derived, extra_forwards
        from c9_receipts import negative_ok
        from coverage import extra_tables
        here = Path(__file__).resolve().parent
        bt = here.parents[1] / "src/binary_translation"
        api = here.parents[1] / "src/native_bridge_support/android_api"
        cases = extra_forwards.cases()
        self.assertEqual(len(cases), 33)
        extra, _ = extra_tables(bt)
        self.assertEqual(set(cases), {f"forward:{lib}:{name}" for lib in extra_forwards.TABLES for name in extra[lib]}
                         - derived.keys())
        self.assertLessEqual(set(cases), names((here / "checked.txt").read_text(), "checked")
                             | names((here / "not-yet-tested.txt").read_text(), "pending"))
        text = extra_forwards.source(api)
        for key, spec in {**cases, **extra_forwards.CONTROLS}.items():
            suite, test = spec["test"].split(".")
            self.assertEqual(len(re.findall(rf"^TEST\({suite},\s*{test}\)", text, re.M)), 1, key)
            self.assertIn(f'"{key}"', text)
        # A signature that the ARM64 library does not have is refused.
        for lib, name, wrong in (("libnativehelper", "jniThrowIOException", ("int", "JNIEnv*", "const char*")),
                                 ("libnativehelper", "jniCreateString", ("jstring", "JNIEnv*", "const jchar*")),
                                 ("libwebviewchromium_plat_support", "_ZN7android17GraphicBufferImpl7ReleaseEl",
                                  ("int", "int64_t"))):
            with (self.subTest(name=name), mock.patch.dict(extra_forwards.PLAIN[lib], {name: wrong}),
                  self.assertRaisesRegex(ValueError, "another signature")):
                extra_forwards.verify(api)
        with (mock.patch.dict(extra_forwards.SPECIAL["libwebviewchromium_plat_support"],
                              {"JNI_OnLoad": ("jint", "void*", "struct _JavaVM*")}),
              self.assertRaisesRegex(ValueError, "another signature")):
            extra_forwards.verify(api)
        swap = extra_forwards.CONTROLS["negative:extra_swap"]
        want, got = [5, 1013, 3, 4, 1, 9], [5, 1013, 4, 3, 1, 9]
        for actual, rejected in ((got, True), (want, False), ([5, 1013, 4, 4, 1, 9], False), ([5, 1013, 4, 3, 1, 8], False)):
            self.assertEqual(negative_ok({"status": "mismatch", "expected": [want] * 2, "actual": [actual] * 2}, swap), rejected)

    def test_c9_all_generated_cpp_lexical_guards(self):
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        from c9_jni import fixture_sources as jni_sources
        from c9_procs import fixture_sources as proc_sources, GROUPS, NO_CORE_PFN
        from c9_receipts import validate_cpp_sources

        root = Path(__file__).resolve().parents[2]
        bt = root / "src/binary_translation"
        api = root / "src/native_bridge_support/android_api"
        # Exact texts used by hosted Soong generation, including the copied
        # product prefixes, shared headers and every disjoint generated TU.
        self.assertEqual(validate_cpp_sources(jni_sources(bt)), 8)
        counts = {"egl0": 21, "egl1": 21, "vulkan": 6}
        for group in GROUPS:
            with self.subTest(group=group):
                files, controls = proc_sources(bt, api, group)
                self.assertEqual(len(controls), 5)
                self.assertEqual(validate_cpp_sources(files), counts[group])
                if group == "vulkan":
                    body = "\n".join(files.values())
                    self.assertIn("#include <vulkan/vk_android_native_buffer.h>", body)
                    for name in ("vkAcquireImageANDROID", "vkQueueSignalReleaseImageANDROID",
                                 "vkGetSwapchainGrallocUsageANDROID", "vkGetSwapchainGrallocUsage2ANDROID"):
                        self.assertIn(f",::PFN_{name}>", body)
                    self.assertEqual(NO_CORE_PFN, {"vkGetPhysicalDeviceRefreshableObjectTypesKHR"})

        self.assertEqual(validate_cpp_sources({"good.cc":
            'void f() { const char* s = "}"; /* { */ int x = 0x808e + 1; }'}), 1)
        for text, error in (("namespace x { } }", "extra closing"),
                            ("namespace x {", "unclosed"),
                            ("int x = 0x808e+1;", "hex literal"),
                            ("int x = 0XABCE+1;", "hex literal")):
            with self.subTest(text=text), self.assertRaisesRegex(ValueError, error):
                validate_cpp_sources({"bad.cc": text})

    def test_c10_exact_catalogue_and_all_hosted_prepare_paths(self):
        # The scripts job executes every generator on its actual read-only
        # product inputs before the separately approved compile jobs.
        import hashlib
        import shutil
        import subprocess
        sys.path.insert(0,str(Path(__file__).parent/"mock"))
        from c10_prepare import (GROUPS, C9_ANGLE, case_specs,
                                 negative_specs, validate_catalog,
                                 check_catalog_partition, excluded_graphics)
        from c10_receipts import read_plan, parse, negative_ok
        from c9_receipts import validate_cpp_sources
        from coverage import names

        catalog=validate_catalog()
        here=Path(__file__).resolve().parent
        root=here.parents[1]/"src"
        proxy=Path("binary_translation/android_api/digitalis_extra_proxy")
        api=Path("native_bridge_support/android_api")
        pending=names((here/"not-yet-tested.txt").read_text(),"pending")
        checked=names((here/"checked.txt").read_text(),"checked")
        # Check both merge orders without changing any actual ledger.
        # Registered candidates are in the checked list; the two ANGLE
        # entries were measured before them.
        platform = {k for k, v in catalog.items() if v[1] == "platform-specific"}
        self.assertEqual(len(platform), 61)
        prior_pending = pending | platform | C9_ANGLE
        prior_checked = checked - C9_ANGLE
        check_catalog_partition(catalog, prior_pending, prior_checked, excluded_graphics(""))
        relocated = excluded_graphics("\n".join(f"{k}\t1\t-\tOther public platform" for k in sorted(platform)))
        self.assertEqual(relocated, platform)
        check_catalog_partition(catalog, prior_pending-platform-C9_ANGLE,
                                prior_checked|C9_ANGLE, relocated)
        with self.assertRaisesRegex(ValueError, "multiple coverage lists"):
            check_catalog_partition(catalog, prior_pending, prior_checked, relocated)
        with self.assertRaisesRegex(ValueError, "candidate or unrelated"):
            candidate = next(k for k, v in catalog.items() if v[2].startswith("candidate-"))
            check_catalog_partition(catalog, prior_pending-{candidate},
                                    prior_checked-{candidate}, {candidate})
        # A candidate is in one of the two lists: not in both, and not in neither.
        for lists, message in (((prior_pending|{candidate}, prior_checked|{candidate}), "both checked and pending"),
                               ((prior_pending-{candidate}, prior_checked-{candidate}), "inventory changed")):
            with self.assertRaisesRegex(ValueError, message):
                check_catalog_partition(catalog, *lists, set())
        self.assertRaises(ValueError, excluded_graphics,
                          "proc:vulkan:vkFake*\t2\t0123456789abcdef\tNot an exact row")
        self.assertEqual(len(GROUPS),6)
        candidates=set()
        scenarios=set()
        inputs=[proxy/"Android.bp",proxy/"digitalis_extra_libegl_trampolines.cc",
                proxy/"digitalis_extra_libvulkan_trampolines.cc"]
        inputs += [api/"libvulkan/proxy"/n for n in
                   ("vulkan_trampolines.cc","trampolines_arm64_to_x86_64-inl.h",
                    "custom_trampolines_arm64_to_x86_64.json")]
        inputs += [api/"libEGL/proxy"/n for n in ("egl_trampolines.cc","opengl_trampolines-inl.h")]
        inputs += [api/lib/"proxy/trampolines_arm64_to_x86_64-inl.h" for lib in ("libGLESv2","libGLESv3")]
        inputs += [api/"libGLESv2/proxy/gles2_trampolines.cc",api/"libGLESv3/proxy/gles3_trampolines.cc"]
        for group in GROUPS:
            with self.subTest(group=group), tempfile.TemporaryDirectory() as temp:
                top=Path(temp)/"aosp"; libs=top/"frameworks/libs"
                for relative in inputs:
                    target=libs/relative;target.parent.mkdir(parents=True,exist_ok=True)
                    shutil.copy2(root/relative,target)
                bp=libs/proxy/"Android.bp";old=bp.read_text()
                manifest=Path(temp)/"manifest.json"
                proc=subprocess.run([sys.executable,"-I","-B",str(here/"mock/c10_prepare.py"),
                    str(top),str(manifest),group],text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
                self.assertEqual(proc.returncode,0,proc.stdout)
                plan=read_plan(manifest,group)
                self.assertEqual(plan["cases"],case_specs(group))
                self.assertEqual(plan["negative"],negative_specs(group))
                self.assertTrue(plan["cases"])
                self.assertFalse(candidates & set(plan["cases"]))
                candidates.update(k for k in plan["cases"] if "#" not in k)
                scenarios.update(k for k in plan["cases"] if "#" in k)
                files={n:libs/proxy/n for n in plan["fixture_sha256"]}
                self.assertTrue(all(p.is_file() for p in files.values()))
                if group in ("vkflat","vxearly","vxlate","vkspecial"):
                    primary=files["digitalis_ci_c10_vulkan_bridge.cc"].read_text()
                    self.assertNotIn("kDigitalisLibVulkanOverrides",primary)
                    self.assertEqual(primary.count("GuestAddr Direct("),1)
                    if group!="vkflat":
                        extra=files["digitalis_ci_c10_vulkan_extra.cc"].read_text()
                        self.assertIn("C10FindVulkanExtra(",extra)
                        self.assertNotIn("REGISTER_DIGITALIS_EXTRA_TRAMPOLINE_OVERRIDES(",extra)
                for name,p in files.items():
                    self.assertEqual(hashlib.sha256(p.read_bytes()).hexdigest(),plan["fixture_sha256"][name])
                self.assertEqual(validate_cpp_sources({n:p.read_text() for n,p in files.items()}),len(files))
                marker='    name: "libberberis_digitalis_extra_proxy_arm64_unit_tests",'
                before,tail=old.split(marker)
                newpre,newtail=bp.read_text().split(marker)
                self.assertEqual(before,newpre)
                self.assertEqual(tail.partition("\n}\n")[2],newtail.partition("\n}\n")[2])
                for name in files:
                    if name.endswith(".cc"):self.assertIn('"'+name+'"',newtail)
                for relative in inputs:
                    if relative!=proxy/"Android.bp":
                        self.assertEqual((libs/relative).read_bytes(),(root/relative).read_bytes())
        self.assertEqual(len(candidates),599)
        self.assertEqual(sum(spec["vectors"] for group in GROUPS for key,spec in case_specs(group).items()
                             if "#" not in key),2728)
        self.assertEqual(len(scenarios),5)
        self.assertTrue({k.partition("#")[0] for k in scenarios} <= candidates)
        self.assertTrue(candidates <= pending | checked)
        self.assertFalse(candidates & pending & checked)
        self.assertEqual(candidates,{k for k,v in catalog.items() if v[2].startswith("candidate-")})

        # A parser-only unit control models receipt framing. It does NOT
        # count as the real changed-input controls in the full hosted jobs.
        key="negative:c10_fixture_parser"
        spec={"test":"DISABLED_DigitalisC10fake.Control","vectors":2}
        entry=[1,1,0,123,1,1,2,1,1,0]
        def receipt(vector,host,after):
            e=entry+[len(host)]+host+after
            return str(vector), ",".join(format(v,"x") for v in [len(e),*e])+","
        def raw(host_change,guest_change):
            lines=[]
            for v in range(2):
                _,e=receipt(v,[1,7,9],[10])
                _,a=receipt(v,[1,7,8 if host_change else 9],[11 if guest_change else 10])
                lines.append(f"C10\t{key}\t{v}\t{e}\t{a}")
                lines.append("fixture.h:1: Failure")
            return "\n".join(lines)+"\n[  FAILED  ] "+spec["test"]+" (1 ms)\n"
        self.assertTrue(negative_ok(parse(raw(True,False),key,spec,1),spec))
        self.assertFalse(negative_ok(parse(raw(False,True),key,spec,1),spec))
        with self.assertRaises(ValueError):parse(raw(True,True),key,spec,0)

    def test_c10_exact_known_wrong_and_independent_signal_receipts(self):
        # Parser-only synthetic receipts: never launch a faulting process.
        # These in-memory policy examples are not product observations and
        # are never written to the real, independently reviewed policy.
        import signal
        from unittest import mock
        sys.path.insert(0,str(Path(__file__).parent/"mock"))
        import c10_receipts as c10

        keys=("proc:vulkan:ordinary_fixture_value",
              "proc:vulkan:ordinary_fixture_termination",
              "proc:vulkan:ordinary_fixture_equal")
        specs={k:{"test":"DISABLED_DigitalisC10fake.C"+str(i),"vectors":2}
               for i,k in enumerate(keys)}
        prefix=[1,1,0,123,1,1,2,1,1,0]
        def raw(key,value=9,complete=True,entered=True):
            spec=specs[key]
            e=prefix+[3,1,7,9,10]
            a=prefix+[3,1,7,value,10]
            if not entered:a[4]=0
            def words(v):return ",".join(format(w,"x") for w in [len(v),*v])+","
            lines=["[ RUN      ] "+spec["test"]]
            for i in range(2 if complete else 1):
                lines.append(f"C10\t{key}\t{i}\t{words(e)}\t{words(a)}")
                if e!=a:lines.append("fixture.h:1: Failure")
            if complete:
                lines.append(("[       OK ] " if e==a else "[  FAILED  ] ")+spec["test"]+" (1 ms)")
            return "\n".join(lines)+"\n"

        value,termination,equal=keys
        mismatch=c10.parse(raw(value,8),value,specs[value],1)
        ended=c10.parse(raw(termination,complete=False),termination,specs[termination],-signal.SIGABRT)
        self.assertEqual(ended["status"],"signal")
        self.assertEqual(ended["signal"],"SIGABRT")
        self.assertEqual(len(ended["actual"]),1)
        self.assertFalse(c10.negative_ok(ended,specs[termination]))
        self.assertEqual(c10.classify(mismatch,specs[value],{})["verdict"],"mismatch")
        self.assertEqual(c10.classify(ended,specs[termination],{})["verdict"],"signal")
        with self.assertRaises(ValueError):
            c10.parse("no named test ran",termination,specs[termination],-signal.SIGABRT)
        # A check that failed beside the compared values is not covered by them.
        with self.assertRaisesRegex(ValueError,"3 failed checks, but 2"):
            c10.parse(raw(value,8)+"other.cc:2: Failure\n",value,specs[value],1)

        # Addresses move with every process. The same failure must keep the
        # same receipt, and a pointer to another object must change it.
        def moved(base,wrong):
            e=prefix+[3,1,base+16,base+32,10]
            a=prefix+[3,1,base+16,wrong,10]
            return c10.failure_receipt({"status":"mismatch","expected":[[len(e),*e]],
                                        "actual":[[len(a),*a]]},{"vectors":1})
        first,second=0x55d000000000,0x7f1200000000
        self.assertEqual(moved(first,first+16),moved(second,second+16))
        self.assertEqual(moved(first,first+16)["vectors"][0]["differences"],[[14,"expected[14]","expected[13]"]])
        self.assertEqual(moved(first,first+64)["vectors"][0]["differences"],[[14,"expected[14]","actual[14]"]])
        self.assertEqual(moved(first,0)["vectors"][0]["differences"],[[14,"expected[14]",0]])
        for good in (moved(first,first+16),moved(first,first+64),moved(first,0)):
            self.assertTrue(c10.valid_failure_receipt(good,{"vectors":1}))
        for e,a in (("expected[15]",0),("actual[14]",0),(first,0),("expected[14]","actual[15]"),("expected[14]","any")):
            bad=moved(first,0)
            bad["vectors"][0]["differences"]=[[14,e,a]]
            self.assertFalse(c10.valid_failure_receipt(bad,{"vectors":1}))

        # These two examples are deliberately synthetic, including the
        # example run URL used only to exercise the strict format parser.
        def entry(row,key):
            return {"receipt":c10.failure_receipt(row,specs[key]),
                    "reason":"synthetic policy unit fixture",
                    "evidence":"https://github.com/ModAVD/ModAVDDigitalis/actions/runs/1/job/2"}
        examples={value:entry(mismatch,value),termination:entry(ended,termination)}
        def policy_text(entries):
            return json.dumps({"schema":1,"entries":entries})
        policy=c10.read_policy(policy_text(examples),specs)
        self.assertEqual(c10.classify(mismatch,specs[value],policy)["verdict"],"known-wrong")
        self.assertEqual(c10.classify(ended,specs[termination],policy)["verdict"],"known-wrong")
        self.assertEqual(c10.classify(c10.parse(raw(value,7),value,specs[value],1),
                                      specs[value],policy)["verdict"],"known-wrong-changed")
        self.assertEqual(c10.classify(c10.parse(raw(value),value,specs[value],0),
                                      specs[value],policy)["verdict"],"known-wrong-changed")
        self.assertEqual(c10.classify(c10.parse(raw(value,8,entered=False),value,specs[value],1),
                                      specs[value],policy)["status"],"not-executed")
        self.assertEqual(c10.classify(c10.parse(raw(termination,complete=False),termination,
                                                specs[termination],-signal.SIGTERM),
                                      specs[termination],policy)["verdict"],"known-wrong-changed")
        with self.assertRaises(ValueError):
            c10.read_policy(policy_text({"proc:vulkan:*":examples[value]}),specs)
        malformed=json.loads(policy_text(examples))
        malformed["entries"][value]["receipt"]["vectors"][0]["differences"][0][2]="wildcard"
        with self.assertRaises(ValueError):
            c10.read_policy(json.dumps(malformed),specs)
        with self.assertRaises(ValueError):
            c10.read_policy('{"schema":1,"schema":1,"entries":{}}',specs)
        with self.assertRaises(ValueError):
            c10.read_policy(policy_text({value:{**examples[value],"reason":""}}),specs)

        # Independently exercise the actual run/summary code with a fake
        # subprocess result provider. No executable or signal is invoked.
        replies={specs[value]["test"]:(1,raw(value,8)),
                 specs[termination]["test"]:(-signal.SIGABRT,raw(termination,complete=False)),
                 specs[equal]["test"]:(0,raw(equal))}
        def fake_process(argv,**kwargs):
            name=argv[-1].removeprefix("--gtest_filter=")
            code,stdout=replies[name]
            return c10.sp.CompletedProcess(argv,code,stdout)
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp)
            manifest=root/"input.json"
            inventory=root/"inventory.txt"
            out=root/"android-c10-results-fixture"
            manifest.write_text(json.dumps({"cases":specs,"negative":{},
                                             "fixture_sha256":{"fixture.cc":"0"*64}}))
            inventory.write_text("\n".join(keys)+"\n")
            with (mock.patch.object(c10,"GROUPS",("fixture",)),
                  mock.patch.object(c10,"case_specs",return_value=specs),
                  mock.patch.object(c10,"negative_specs",return_value={}),
                  mock.patch.object(c10,"load_policy",return_value=(policy,"fixture-policy")),
                  mock.patch.object(c10.sp,"run",side_effect=fake_process) as process):
                self.assertFalse(c10.run(root,manifest,out,"fixture",inventory))
                self.assertEqual(process.call_count,3)
                for spec in specs.values():
                    self.assertTrue((out/(spec["test"]+".txt")).is_file())
                    self.assertTrue((out/(spec["test"]+".exit.json")).is_file())
                results={r["entry"]:r for r in json.loads((out/"results.json").read_text())}
                self.assertEqual(results[value]["verdict"],"known-wrong")
                self.assertEqual(results[termination]["verdict"],"known-wrong")
                self.assertEqual(results[equal]["verdict"],"observed")
                brief=root/"brief.md"
                self.assertFalse(c10.summary(root,inventory,brief))
                self.assertIn(f"- `{termination}`: SIGABRT after 1 of 2 vectors",brief.read_text())
                self.assertIn(f"- `{value}`: vector 0: words [14]",brief.read_text())
                self.assertNotIn("What fails",brief.read_text())
                # A changed independently measured value is red, even if
                # all other named cases still match their exact policy.
                replies[specs[value]["test"]]=(0,raw(value))
                self.assertTrue(c10.run(root,manifest,out,"fixture",inventory))
                self.assertTrue(c10.summary(root,inventory,brief))
                self.assertIn(f"- {value}: known-wrong-changed",brief.read_text())
                self.assertEqual(process.call_count,6)
                results={r["entry"]:r for r in json.loads((out/"results.json").read_text())}
                self.assertEqual(results[value]["verdict"],"known-wrong-changed")
                self.assertEqual(results[termination]["verdict"],"known-wrong")
                self.assertEqual(results[equal]["verdict"],"observed")
                replies[specs[value]["test"]]=(1,raw(value,8))
                self.assertFalse(c10.run(root,manifest,out,"fixture",inventory))
                exit_path=out/(specs[termination]["test"]+".exit.json")
                exit_path.write_text(json.dumps({"completed":True,"returncode":-signal.SIGTERM}))
                self.assertTrue(c10.summary(root,inventory))

        self.check_c10_entry_needs_all_receipts(c10)

        # A known wrong scenario keeps its entry pending, like a known wrong entry.
        with tempfile.TemporaryDirectory() as tmp:
            mock_dir=Path(tmp)/"mock"
            mock_dir.mkdir()
            file=mock_dir/"c10-known-wrong.json"
            scenario=value+"#unit-scenario"
            file.write_text(policy_text({scenario:examples[value]}))
            with (mock.patch.object(c10,"HERE",mock_dir),mock.patch.object(c10,"KNOWN_WRONG",file),
                  mock.patch.object(c10,"GROUPS",("fixture",)),
                  mock.patch.object(c10,"case_specs",return_value={**specs,scenario:specs[value]})):
                (Path(tmp)/"not-yet-tested.txt").write_text(value+"\n")
                self.assertEqual(set(c10.load_policy()[0]),{scenario})
                (Path(tmp)/"not-yet-tested.txt").write_text("")
                with self.assertRaisesRegex(ValueError,"must stay in not-yet-tested"):
                    c10.load_policy()

        # The real policy is read-only and must always validate against
        # the current ordinary candidate specs, whether empty or populated
        # by a later review of actual CI receipts.
        actual_policy,digest=c10.load_policy()
        self.assertRegex(digest,r"^[0-9a-f]{64}$")
        self.assertIsInstance(actual_policy,dict)


    def check_c10_entry_needs_all_receipts(self,c10):
        """An entry with a scenario in another group counts only if both receipts are equal."""
        from unittest import mock
        entry,scenario="proc:vulkan:unit_entry","proc:vulkan:unit_entry#unit-chain"
        specs={"one":{entry:{"test":"DISABLED_DigitalisC10one.Entry","vectors":2}},
               "two":{scenario:{"test":"DISABLED_DigitalisC10two.Chain","vectors":2}}}
        def raw(key,spec,value):
            words=lambda v:",".join(format(w,"x") for w in [len(v),*v])+","
            lines=["[ RUN      ] "+spec["test"]]
            for i in range(2):
                lines.append(f"C10\t{key}\t{i}\t{words([1,1,7])}\t{words([1,1,value])}")
                if value!=7:lines.append("fixture.h:1: Failure")
            lines.append(("[       OK ] " if value==7 else "[  FAILED  ] ")+spec["test"]+" (1 ms)")
            return "\n".join(lines)+"\n"
        def verdict(bad=None,change=lambda root:None):
            with tempfile.TemporaryDirectory() as tmp:
                root=Path(tmp)
                for group,cases in specs.items():
                    out=root/f"android-c10-results-{group}"
                    out.mkdir()
                    rows=[]
                    for key,spec in cases.items():
                        text,code=raw(key,spec,8 if key==bad else 7),int(key==bad)
                        (out/(spec["test"]+".txt")).write_text(text)
                        (out/(spec["test"]+".exit.json")).write_text(json.dumps({"completed":True,"returncode":code}))
                        rows.append(c10.classify(c10.parse(text,key,spec,code),spec,{}))
                    (out/"results.json").write_text(json.dumps(rows))
                    (out/"manifest.json").write_text(json.dumps(
                        {"cases":cases,"negative":{},"fixture_sha256":{"fixture.cc":"0"*64}}))
                change(root)
                row,=c10.accepted_receipts(root,{entry})
                return measurement_error(entry,row,set())
        def damage(name,text=None):
            def change(root):
                path=root/name
                path.unlink() if text is None else path.write_text(text)
            return change
        with (mock.patch.object(c10,"GROUPS",("one","two")),
              mock.patch.object(c10,"case_specs",side_effect=lambda group:specs[group]),
              mock.patch.object(c10,"negative_specs",return_value={})):
            self.assertEqual(set(c10.entry_receipts()[entry]),{entry,scenario})
            self.assertIsNone(verdict())
            chain="android-c10-results-two/DISABLED_DigitalisC10two.Chain"
            for bad,change in ((entry,None),(scenario,None),(None,damage(chain+".txt")),(None,damage(chain+".exit.json")),
                               (None,damage(chain+".exit.json",'{"completed":true,"returncode":1}')),
                               (None,damage(chain+".txt",raw(scenario,specs["two"][scenario],8))),
                               (None,damage("android-c10-results-two/results.json","[]")),
                               (None,damage("android-c10-results-one/manifest.json"))):
                with self.subTest(bad=bad,change=change):
                    self.assertIn(f"Unverified: {entry}",verdict(bad,change or (lambda root:None)))
        with (mock.patch.object(c10,"GROUPS",("two",)),
              mock.patch.object(c10,"case_specs",side_effect=lambda group:specs[group]),
              self.assertRaisesRegex(ValueError,"without the values of its entry")):
            c10.entry_receipts()

    def test_c9_all_prepare_paths_write_exact_fixtures(self):
        import hashlib
        import shutil
        from coverage import TABLE
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        from c9_jni import prepare as prepare_jni, cases as jni_cases
        from c9_procs import prepare as prepare_procs, cases as proc_cases, GROUPS, catalog
        from c9_receipts import read_plan, validate_manifest, validate_cpp_sources
        from dynamic_forwarding import VULKAN_GEN

        root = Path(__file__).resolve().parents[2] / "src"
        proxy = Path("binary_translation/android_api/digitalis_extra_proxy")
        api = Path("native_bridge_support/android_api")
        # Only the read inputs of the real generators, not a full AOSP
        # checkout. Each group owns a fresh miniature build tree.
        inputs = [Path("binary_translation/jni") / x for x in
                  ("api.json", "jni_trampolines.cc", "guest_jni_trampolines.cc")]
        inputs += [proxy / "Android.bp"]
        inputs += [p.relative_to(root) for p in (root / proxy).glob("digitalis_extra_*_trampolines.cc")]
        import d12_env
        import extra_forwards
        inputs += [api / p for p in (*d12_env.inputs(), *extra_forwards.inputs())]
        inputs += [api / lib / TABLE for lib in ("libEGL", "libvulkan")]
        inputs += [api / "libEGL/proxy" / x for x in
                   ("egl_trampolines.cc", "opengl_trampolines-inl.h")]
        inputs += [api / "libvulkan/proxy/vulkan_trampolines.cc"]
        marker = '    name: "libberberis_digitalis_extra_proxy_arm64_unit_tests",'

        def module(text):
            pre, tail = text.split(marker)
            body, end, rest = tail.partition("\n}\n")
            self.assertTrue(end)
            return pre, body, rest

        def list_field(body, name):
            matches = re.findall(r"(?ms)^    " + name + r": \[(.*?)\],", body)
            self.assertLessEqual(len(matches), 1)
            return re.findall(r'"([^"]+)"', matches[0]) if matches else []

        sizes = {"jni": (300, 8, 4), "egl0": (1722, 21, 5),
                 "egl1": (1722, 21, 5), "vulkan": (231, 6, 5)}
        for group in ("jni", *GROUPS):
            with self.subTest(group=group), tempfile.TemporaryDirectory() as temp:
                top = Path(temp) / "aosp"
                libs = top / "frameworks/libs"
                for relative in inputs:
                    target = libs / relative
                    target.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(root / relative, target)
                dst = libs / proxy
                bp = dst / "Android.bp"
                original = bp.read_text()
                manifest = Path(temp) / "manifest.json"
                with contextlib.redirect_stdout(io.StringIO()) as output:
                    if group == "jni":
                        prepare_jni(top, manifest)
                    else:
                        prepare_procs(top, manifest, group)
                count, file_count, control_count = sizes[group]
                self.assertIn(str(count), output.getvalue())
                plan = validate_manifest(read_plan(manifest), group, None)
                expected_cases = jni_cases() if group == "jni" else proc_cases(group)
                self.assertEqual(plan["cases"], expected_cases)
                self.assertEqual(len(plan["cases"]), count)
                self.assertEqual(len(plan["negative"]), control_count)
                generated = {p.name: p for p in dst.glob("digitalis_ci_c9_*")}
                self.assertEqual(len(generated), file_count)
                self.assertEqual(set(generated), set(plan["fixture_sha256"]))
                for name, file in generated.items():
                    self.assertEqual(hashlib.sha256(file.read_bytes()).hexdigest(),
                                     plan["fixture_sha256"][name])
                self.assertEqual(validate_cpp_sources({n: p.read_text() for n, p in generated.items()}),
                                 file_count)
                # The only edit in the copied AOSP inputs is the target
                # test-only Android.bp, with its source/header additions.
                for relative in inputs:
                    if relative != proxy / "Android.bp":
                        self.assertEqual((libs / relative).read_bytes(), (root / relative).read_bytes())
                before, old_body, old_rest = module(original)
                after, new_body, new_rest = module(bp.read_text())
                self.assertEqual((after, new_rest), (before, old_rest))
                self.assertCountEqual(list_field(new_body, "srcs"),
                    list_field(old_body, "srcs") + [n for n in generated if n.endswith(".cc")])
                if group == "jni":
                    headers = ["jni_headers", "libopenjdkjvmti_headers", "libberberis_jni_headers",
                               "libberberis_guest_loader_headers", "libberberis_guest_os_primitives_headers",
                               "libberberis_native_bridge_headers"]
                    gen = ["libberberis_jni_gen_headers", "libberberis_jvmti_gen_headers",
                           "libberberis_jvmti_ext_gen_headers"]
                    includes = ["frameworks/libs/binary_translation/jni"]
                    flags = []
                    guard = generated["digitalis_ci_c9_jni_loader_guard.cc"].read_text()
                    self.assertIn("std::abort()", guard)
                    for name in ("GetInstance", "GetExportedNamespace", "DlSym", "DlOpenExt"):
                        self.assertIn(f"GuestLoader::{name}(", guard)
                        self.assertIn(f'UnexpectedLoaderCall("{name}")', guard)
                    self.assertNotIn("classification", plan)
                else:
                    headers = ["hwvulkan_headers", "vulkan_headers", "libberberis_guest_loader_headers",
                               "libberberis_guest_os_primitives_headers"]
                    gen = [VULKAN_GEN] if group == "vulkan" else []
                    includes = ["frameworks/libs/native_bridge_support/android_api/libvulkan/proxy",
                                "frameworks/libs/native_bridge_support/android_api/libEGL/proxy",
                                "frameworks/libs/native_bridge_support/android_api/libEGL/proxy/include",
                                "frameworks/native/opengl/include"]
                    flags = ["-DVK_USE_PLATFORM_ANDROID_KHR"]
                    self.assertEqual(sum(plan["classification"].values()), len(catalog()))
                self.assertCountEqual(list_field(new_body, "header_libs"),
                                      list_field(old_body, "header_libs") + headers)
                self.assertEqual(list_field(new_body, "generated_headers"), gen)
                self.assertEqual(list_field(new_body, "include_dirs"), includes)
                self.assertEqual(list_field(new_body, "cflags"), flags)

    def test_remaining_ordinary_callback_source_and_receipts(self):
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        from remaining_forwarding import (cases, parse_case, callback_keys, AGGREGATE, WORDS,
                                          parse_signature, normal_source, add_test_sources,
                                          CAMERA_REGISTER, CAMERA_ID_INDEXES, CAMERA_IDS,
                                          CAMERA_NEGATIVES, verify_camera_negative)
        plan = cases()
        self.assertEqual(len(plan), 28)
        self.assertEqual(len(callback_keys()), 27)
        self.assertEqual(sum(r["vectors"] for r in plan.values()), 56)
        counts = measured_counts(set(plan))
        self.assertEqual(counts["ordinary-callback"], 27)
        self.assertEqual(counts["aggregate-return"], 1)
        self.assertEqual(counts["other"], 0)
        checked = set((Path(__file__).parent / "checked.txt").read_text().splitlines())
        pending = set((Path(__file__).parent / "not-yet-tested.txt").read_text().splitlines())
        self.assertTrue(set(plan) <= checked)
        self.assertFalse(set(plan) & pending)
        signature = "auto(void*, auto(*)(void*, int32_t) -> int32_t, void*) -> void"
        args, result = parse_signature(signature, "auto(")
        self.assertEqual(args, ["void*", "auto(*)(void*, int32_t) -> int32_t", "void*"])
        self.assertEqual(result, "void")
        callback, ret = parse_signature(args[1], "auto(*)(")
        self.assertEqual(callback, ["void*", "int32_t"])
        self.assertEqual(ret, "int32_t")
        expression = f"GetTrampolineFunc<{signature}>()"
        generated = normal_source({"Synthetic": (expression, args, result,
                                   {1: (callback, ret, 0, 2)})}, "libaaudio")
        self.assertIn("FireOrdinaryCallback<0>(a1, 0, a2)", generated)
        self.assertIn("state.cpu.x[2] = CallbackWord(cb_records[0]);", generated)
        self.assertIn("AppendExpectedCallback<0, int32_t, void*, int32_t>", generated)
        self.assertIn(expression, generated)
        self.assertIn("binding.func(AsHostCode(Fake_Synthetic), &state)", generated)
        self.assertIn("AppendActualCallback(actual, 0)", generated)
        twin_signature = "auto(auto(*)(void*) -> void, auto(*)(void*) -> void) -> void"
        twin_args, twin_ret = parse_signature(twin_signature, "auto(")
        twin_expression = f"GetTrampolineFunc<{twin_signature}>()"
        twin = normal_source({"SyntheticTwin": (twin_expression, twin_args, twin_ret,
                             {0: (["void*"], "void", 0, None),
                              1: (["void*"], "void", 0, None)})}, "libaaudio")
        ids = re.findall(r"MakeOrdinaryRecorder<0, void, void\*>\((\d+)\)", twin)
        self.assertEqual(len(ids), 2)
        self.assertNotEqual(ids[0], ids[1])
        for slot, function_id in enumerate(ids):
            self.assertIn(f"AppendExpectedCallback<0, void, void*>(expected, {slot}, {function_id})", twin)
        # Match the camera's full receipt shape; the compiled host job runs
        # both negative controls and must observe exactly these ID differences.
        reference = [30] + list(range(1, 31)) + [0] * (WORDS - 31)
        for position, function_id in zip(CAMERA_ID_INDEXES, CAMERA_IDS):
            reference[position] = function_id
        def encode(row):
            return "".join(f"{word:x}," for word in row)
        for test, observed_ids in CAMERA_NEGATIVES.items():
            altered = reference.copy()
            for position, function_id in zip(CAMERA_ID_INDEXES, observed_ids):
                altered[position] = function_id
            def negative_raw(values):
                return ("".join(f"C_REMAIN\t{CAMERA_REGISTER}\t{i}\t{encode(reference)}\t{encode(values)}\n"
                                for i in (0, 1)) +
                        f"[  FAILED  ] {plan[CAMERA_REGISTER]['suite']}.{test} (1 ms)\n")
            verify_camera_negative(negative_raw(altered), 1, test)
            with self.assertRaises(ValueError):
                verify_camera_negative(negative_raw(altered), 0, test)
            with self.assertRaises(ValueError):
                verify_camera_negative(negative_raw(reference), 1, test)
            wrong_other = altered.copy()
            wrong_other[1] ^= 1
            with self.assertRaises(ValueError):
                verify_camera_negative(negative_raw(wrong_other), 1, test)
        for key, spec in plan.items():
            first = "3,1,2,3," + "0," * (WORDS - 4)
            second = "3,a,b,c," + "0," * (WORDS - 4)
            bad = "3,a,b,d," + "0," * (WORDS - 4)
            raw = (f"C_REMAIN\t{key}\t0\t{first}\t{first}\n"
                   f"C_REMAIN\t{key}\t1\t{second}\t{bad}\n"
                   f"[       OK ] {spec['suite']}.{spec['test']} (0 ms)\n")
            expected, actual = parse_case(raw, key)
            self.assertNotEqual(expected, actual)
            self.assertEqual(expected[-1][3], 12)
            self.assertEqual(actual[-1][3], 13)
            for malformed in (raw.replace(first, "2,1,2,3," + "0," * (WORDS - 4)),
                              raw.replace(second, "4,a,b,c,"),
                              raw.replace("\t1\t", "\t0\t"),
                              raw.replace("[       OK ]", "[  FAILED  ]")):
                with self.assertRaises(ValueError):
                    parse_case(malformed, key)
        module = ('cc_test_library {\n    name: "libberberis_digitalis_extra_proxy_arm64_unit_tests",\n'
                  '    srcs: [\n        "digitalis_ci_custom_window_test.cc",\n    ],\n}\n')
        other = module.replace("libberberis_digitalis_extra_proxy_arm64_unit_tests", "other_module")
        changed = add_test_sources(other + module + other)
        self.assertTrue(changed.startswith(other))
        self.assertTrue(changed.endswith(other))
        self.assertEqual(changed.count('"digitalis_ci_remaining_aggregate.cc"'), 1)
        self.assertEqual(changed.count('"digitalis_ci_remaining_camera.cc"'), 1)
        self.assertEqual(changed.count('"digitalis_ci_remaining_media.cc"'), 1)
        self.assertNotIn('"digitalis_ci_remaining_libneuralnetworks.cc"', changed)
        workflow = (Path(__file__).resolve().parents[2] / ".github/workflows/ci.yml").read_text()
        self.assertIn("artifacts/remaining-manifest.json results/remaining", workflow)
        self.assertIn("custom-activity proc remaining-callback aggregate-return "
                      "from-other-cases from-host-test whole-suite var typed-graphics callback-structure itf gfx d12:app d12:program d12:ndk from-guest-case; do", workflow)

    def test_custom_receipts_exact_vector_count_and_separate_methods(self):
        sys.path.insert(0, str(Path(__file__).parent / "mock"))
        from custom_forwarding import cases, parse_case, callback_keys, window_keys
        plan = cases()
        self.assertEqual(len(plan), 9)
        self.assertEqual(sum(spec["vectors"] for spec in plan.values()), 35)
        self.assertFalse(callback_keys() & window_keys())
        counted = measured_counts(set(plan) | {"mock:builder:shared_a"})
        self.assertEqual(counted["custom-callback"], 7)
        self.assertEqual(counted["custom-window-lock"], 2)
        self.assertEqual(counted["other"], 0)
        self.assertEqual(counted["builder-route"], 1)
        self.assertEqual(sum(counted.values()), 10)
        for key, spec in plan.items():
            with self.subTest(key=key):
                words = "1," * spec["words"]
                rows = [f"C_CUSTOM\t{key}\t{i}\t{words}\t{words}\n"
                        for i in range(spec["vectors"])]
                end = f"[       OK ] {spec['suite']}.{spec['test']} (0 ms)\n"
                expected, actual = parse_case("".join(rows) + end, key)
                self.assertEqual(expected, actual)
                bad = rows[0].replace("\t" + words + "\n", "\t" + "2," * spec["words"] + "\n")
                expected, actual = parse_case(bad + "".join(rows[1:]) + end, key)
                self.assertNotEqual(expected, actual)
                for malformed in ("".join(rows[:-1]) + end, rows[0] + "".join(rows) + end,
                                  "".join(rows), "".join(rows).replace(words, "1,") + end):
                    with self.assertRaises(ValueError):
                        parse_case(malformed, key)

    def test_row_parser_separates_named_entries(self):
        self.assertEqual(rows('{"first", DoBadTrampoline, nullptr},\n'
                              '{"second",\n WrapAs<void (*)(int, float)>},', "fixture"),
                         {"first": "DoBadTrampoline", "second": "WrapAs<void (*)(int"})
        with self.assertRaises(ValueError):
            rows('{"same", 8},\n{"same", 8},', "fixture")


if __name__ == "__main__":
    unittest.main()

