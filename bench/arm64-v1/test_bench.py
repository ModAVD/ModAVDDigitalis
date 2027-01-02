"""Offline regression tests. All timings below are deliberately synthetic test inputs."""

import copy
import csv
import json
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest.mock import patch

import bench
import dashboard
import limits
import packages
import records
import report
import runner
from accuracy import check, details
from cpu import workloads as w


class TestPackages(unittest.TestCase):
    def test_live_semver(self):
        entries = []
        for name in ("v1.9.2", "v1.10.1", "v1.8.1", "v2.0.0", "v3.0.0", "random"):
            asset = {"name": f"modavd-digitalis-{name[1:]}.zip", "digest": "sha256:" + "1" * 64}
            entries.append(
                dict(tag_name=name, assets=[asset], draft=name == "v2.0.0", prerelease=name == "v3.0.0")
            )
        with patch.object(packages, "read_url", return_value=json.dumps(entries).encode()):
            catalog = packages.stable()
        self.assertEqual(list(packages.select(catalog)), ["v1.9.2", "v1.10.1"])
        self.assertEqual(list(packages.select(catalog, candidate=True)), ["v1.10.1"])
        self.assertEqual(
            list(packages.select(catalog, ["1.9.2"], with_upstream=True)), ["upstream", "v1.9.2"]
        )

    def test_offline(self):
        with patch.object(packages, "read_url", side_effect=AssertionError("network used")):
            locked = packages.stable(True)
            self.assertEqual(len(locked), 9)
            for v in [["v8.0.0"], ["1.2.4", "v1.2.4"]]:
                with self.assertRaises(ValueError):
                    packages.select(locked, v)
            with tempfile.TemporaryDirectory() as tmp:
                with self.assertRaises(ValueError):
                    packages.download(locked["v1.2.4"], Path(tmp), offline=True)

    def test_pagination(self):
        first = [dict(tag_name="ignore", draft=True)] * 100
        latest = dict(
            tag_name="v4.0.0",
            draft=False,
            prerelease=False,
            assets=[dict(name="modavd-digitalis-4.0.0.zip", digest="sha256:" + "e" * 64)],
        )
        with patch.object(
            packages, "read_url", side_effect=[json.dumps(first), json.dumps([latest])]
        ) as call:
            self.assertEqual(list(packages.stable()), ["v4.0.0"])
            self.assertIn("page=2", call.call_args[0][0])

    def test_bundle(self):
        with tempfile.TemporaryDirectory() as tmp:
            here = Path(tmp)
            members = {packages.LIB: b"bridge", packages.RUNNER: b"runner"}
            manifest = "".join(f"{check.sha(data)}  {path}\n" for path, data in members.items()).encode()
            for name, more in [
                ("ok", {}),
                ("extra", {"system/foo": b"x"}),
                ("bad", {packages.LIB: b"changed"}),
                ("outside", {"system/../../file": b"x"}),
                ("backslash", {"system/..\\file": b"x"}),
            ]:
                z = here / (name + ".zip")
                with zipfile.ZipFile(z, "w") as archive:
                    archive.writestr("SHA256SUMS", manifest)
                    for path, data in {**members, **more}.items():
                        archive.writestr(path, data)
                if more:
                    with self.assertRaises(ValueError):
                        packages.unpack(z, here / name)
                else:
                    info = packages.unpack(z, here / name, check.sha(manifest))
                    self.assertEqual(info["bridge"], check.sha(b"bridge"))
                    with self.assertRaises(ValueError):
                        packages.inspect(here / name, "0" * 64)
                    with self.assertRaises(ValueError):
                        packages.prepare(here / "pin", {}, here, pinned=z)
                    meta = packages.prepare(here / "new", {}, here, candidate=z)
                    self.assertEqual(meta["candidate"]["sha256"], packages.sha(z))
            self.assertFalse((here / "file").exists())

    def test_reference(self):
        spec, digest = bench.inputs()
        self.assertEqual(digest, "f5c00a35cbce29c824458d39fab2da96907834a059c3797df75c412b965f63cd")
        self.assertEqual(len(spec["binaries"]), 12)
        self.assertEqual(len(list(details.blocks())), 414)


class TestRunner(unittest.TestCase):
    def test_private_cleanup(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            with self.assertRaisesRegex(ValueError, "temporary"):
                bench.clean_private(folder / "results")
            work = folder / ".private-test"
            work.mkdir()
            with (
                patch.object(bench.shutil, "rmtree", side_effect=PermissionError) as delete,
                patch.object(bench.time, "sleep"),
                patch.object(bench, "log") as log,
            ):
                bench.clean_private(work)
                self.assertEqual(delete.call_count, 4)
                log.assert_called_once()
            bench.clean_private(work)
            self.assertFalse(work.exists())

    def test_platform_cli(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "tools").mkdir()
            (root / "modavd.exe").write_bytes(b"GUI")
            with patch.object(runner, "WIN", True):
                with self.assertRaisesRegex(ValueError, "tools/modavd.exe"):
                    runner.find_cli(root)
                (root / "tools/modavd.exe").write_bytes(b"CLI")
                self.assertEqual(runner.find_cli(root).read_bytes(), b"CLI")
            with patch.object(runner, "WIN", False):
                (root / "modavd").write_bytes(b"Linux CLI")
                self.assertEqual(runner.find_cli(root).read_bytes(), b"Linux CLI")

    def test_record_archive(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            raw = folder / "raw"
            raw.mkdir()
            (raw / "plan.json").write_text("{}")
            for leg in range(1, 4):
                (raw / f"0{leg}-google.acc.suite.bin.xz").write_bytes(b"same raw bytes")
            (folder / ".private-local").mkdir()
            (folder / ".private-local" / "private-path").write_bytes(b"private")
            for name in records.VIEWS:
                (folder / name).write_bytes(b"test")
            hashes = report.raw_hashes(folder)
            meta = dict(env={"date": "2026-12-30T00:16:15+08:00"}, raw_hashes=hashes)
            path = records.pack(folder, meta)
            with zipfile.ZipFile(path) as z:
                self.assertEqual(len([n for n in z.namelist() if n.startswith("captures/")]), 1)
                self.assertFalse(any("private" in n for n in z.namelist()))
            dest = records.restore(path, folder / "restored")
            self.assertEqual(report.raw_hashes(dest), hashes)
            self.assertEqual(records.filename(report.summary_only(meta)), path.name)
            self.assertFalse((dest / "report.html").exists())
            with self.assertRaises(ValueError):
                records.restore(path, dest)
            bad = folder / "bad.zip"
            with zipfile.ZipFile(bad, "w") as z:
                z.writestr("raw.sha256", "0" * 64 + "  raw/plan.json\n")
                z.writestr("raw/plan.json", "edited")
            with self.assertRaisesRegex(ValueError, "raw index"):
                records.restore(bad, folder / "invalid")
            self.assertFalse((folder / "invalid").exists())
            with self.assertRaises(ValueError):
                list(records.entries("0" * 64 + "  raw/../extra\n"))

    def test_schedule(self):
        keys = ["google", "upstream", "pinned", "v1.2.4", "v1.2.5"]
        a, b, c = runner.plan(keys)
        self.assertEqual(a, ["google", "v1.2.5", "upstream", "v1.2.4", "pinned"])
        self.assertEqual(a[::-1], b)
        self.assertEqual(a[2:] + a[:2], c)
        for bad in ([], ["google"], ["candidate", "google"], ["google", "candidate", "candidate"]):
            with self.assertRaises(ValueError):
                runner.plan(bad)

    def test_private_root(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            lab = runner.Lab(root / "lab", root / "log", 42100)
            lab.directory.mkdir()
            cfg = dict(scriptAdbServerPort=42149, adbServerPort=42150, portBase=42100, instances={})
            runner.write(lab.state, cfg)
            with self.assertRaises(ValueError):
                lab.guard()
            lab.created = True
            lab.guard()
            for wrong in [
                dict(scriptAdbServerPort=5037),
                dict(adbServerPort=5037),
                dict(instances={"1": {}}),
                dict(shareDefaultAdbServer=True),
                dict(sdkRoot="other"),
            ]:
                report.save_json(lab.state, {**cfg, **wrong})
                with self.assertRaises(ValueError):
                    lab.guard()

    def test_parse_trials(self):
        rows = "\n".join(f"trial {t} 10 20 30 1 2 3" for t in range(10))
        parsed, kind = w.parse_rows("backend neon\n" + rows, "pixel", "arm")
        self.assertEqual((parsed[0][2], kind), (30, "backend neon"))
        for invalid in [
            rows,
            "backend baseline\n" + rows,
            "backend neon\n" + rows.replace("trial 0", "trial 1"),
        ]:
            with self.assertRaises(ValueError):
                w.parse_rows(invalid, "pixel", "arm")

    def test_core(self):
        for val in (True, False):
            label = "validation" if val else "performance"
            crc = w.VALIDATION_CRC if val else w.CRC
            final = w.VALIDATION_FINAL if val else w.FINAL
            values = {**crc, "crcfinal": final[400000]}
            txt = (
                f"2K {label} run parameters for coremark.\nCoreMark Size : 666\nTotal ticks : 12500\n"
                "Compiler flags : --target=aarch64-linux-android37 -O3\nTotal time (secs): 12.5\nIterations/Sec : 32000\n"
                "Iterations : 400000\n"
                + "\n".join(f"{k} : {v}" for k, v in values.items())
                + "\nCorrect operation validated.\nCoreMark 1.0 : 32000 / test / Heap"
            )
            self.assertEqual(w.parse_core(txt, "arm", 400000, val)["ips"], 32000)
            for mode, count in w.LOOPS.items():
                for step in (1, 2, 4):
                    n = count * step
                    run = (
                        txt.replace("400000", str(n))
                        .replace("32000", str(int(n / 12.5)))
                        .replace("aarch64", w.ABI[mode])
                        .replace(values["crcfinal"], final[n])
                    )
                    self.assertEqual(w.parse_core(run, mode, n, val)["crc"]["crcfinal"], final[n])
                    broken = run.replace("crcfinal : " + final[n], "crcfinal : 0xffff")
                    with self.assertRaisesRegex(ValueError, "final checksum"):
                        w.parse_core(broken, mode, n, val)
            for bad in (
                txt.replace("32000", "31000"),
                txt.replace("666", "667"),
                txt.replace("12500", "11500"),
                txt.replace("aarch64", "x86_64"),
                txt.replace("-O3", "-O0"),
                txt.replace(crc["seedcrc"], "0xffff"),
                txt.replace("validated", "failed"),
                txt + "\nERROR!",
                txt + "\nseedcrc : 0x00",
            ):
                with self.assertRaises(ValueError):
                    w.parse_core(bad, "arm", 400000, val)
            with self.assertRaises(ValueError):
                w.parse_core(txt, "arm", 400000, not val)
            short = txt.replace("12.5", "8.0").replace("32000", "50000").replace("12500", "8000")
            with self.assertRaises(ValueError):
                w.parse_core(short, "arm", 400000, val)
            self.assertIsNone(
                w.parse_core(short + "\nMust execute for at least 10 secs", "arm", 400000, val)
            )

    def test_raw_integrity(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            raw = folder / "raw"
            raw.mkdir()
            record = raw / "plan.json"
            record.write_bytes(b"{}")
            report.put(folder / "raw.sha256", report.raw_hashes(folder))
            record.write_bytes(b"{ }")
            with self.assertRaisesRegex(ValueError, "original hashes"):
                report.make(folder)

    def test_duplicate_boot_and_wrong_component(self):
        sha = "1" * 64
        meta = dict(
            boot=sha,
            bridge="libberberis_arm64.so",
            bridge_sha256=sha,
            runner=sha,
            fingerprint="test",
            flags="",
            ro_flags="",
            config=limits.CONFIG,
            online="0-3",
            size="1280x720",
            density="Physical density: 240",
        )
        cpu = dict(meta=meta, version="candidate", profile=runner.PROFILE, leg=0)
        acc = dict(meta, qemu=check.PINS["version"], suite={"exit_code": 0}, fma={"exit_code": 0})
        with (
            patch.object(report, "read", return_value=cpu),
            patch.object(check, "verify", return_value=acc),
        ):
            with self.assertRaisesRegex(ValueError, "Duplicate boot"):
                report.verify_capture(Path(), "candidate", 0, {}, {sha}, {})
            with self.assertRaisesRegex(ValueError, "wrong bridge"):
                report.verify_capture(Path(), "candidate", 0, {"bridge": "2" * 64}, set(), {})
            with self.assertRaisesRegex(ValueError, "wrong bridge"):
                report.verify_capture(
                    Path(), "candidate", 0, dict(bridge=sha, runner="2" * 64), set(), {}
                )
            acc["ro_flags"] = "different"
            with self.assertRaisesRegex(ValueError, "disagree"):
                report.verify_capture(Path(), "candidate", 0, {}, set(), {})


def example(fma=True):
    components = {
        "google": {"name": "Google"},
        "candidate": {"name": "candidate", "manifest": "4" * 64, "bridge": "2" * 64, "runner": "3" * 64},
    }
    groups = {}
    for key, info in components.items():
        boots = groups[key] = []
        for _ in range(3):
            entries = []
            for group, tests in w.WORK.items():
                for mode in w.ABI:
                    for pair in range(w.PAIRS):
                        t = 100 if mode == "native" else 400 if key == "google" else 200
                        rows = []
                        for trial in range(w.TRIALS):
                            times = [t if trial >= w.WARMUP else t * 100 for _ in tests]
                            hashed = list(w.EXPECTED[group][trial])
                            if not fma and mode == "native" and "fma" in tests:
                                times[2] = hashed[2] = 0
                            rows.append(times + hashed)
                        entries.append(dict(test=group, mode=mode, process=pair, rows=rows))
            core = [dict(mode="arm", validation=False, ips=150 if key == "google" else 200)]
            if key == "google":
                core.append(dict(mode="native", validation=False, ips=500))
            meta = dict(bridge_sha256=info.get("bridge", "1" * 64), runner="3" * 64)
            cpu = dict(results=entries, meta=meta, coremark=core, failures=w.validate_rows(entries, fma))

            def stats(n):
                return dict(exact=n - 2, value=n - 1, total=n)

            acc = {}
            for k, n in check.COUNTS.items():
                pin = check.PINS["reference"][k]
                acc[k] = dict(
                    stats(n),
                    sha256="8" * 64,
                    reference_sha256=pin["sha256"],
                    program_sha256=pin["android"],
                )
            acc["suite"].update(
                groups={k: stats(b - a) for k, (a, b) in check.SLICES.items()},
                value=767997,
                exact=767994,
            )
            boots.append((cpu, acc))
    return groups, components


class TestScoring(unittest.TestCase):
    def test_median_and_geomean(self):
        self.assertAlmostEqual(report.gm([25, 400]), 100)
        self.assertEqual(report.speed({"a": 100}, {"a": 40}), {"a": 250})
        with self.assertRaises(ValueError):
            report.speed({"a": 100}, {"b": 40})
        for fma in [True, False]:
            groups, components = example(fma)
            rows = report.reduce_rows(groups, components)
            a, b, c = rows
            self.assertEqual((a["speed"], b["speed"], c["speed"]), (100, 200, 400))
            self.assertEqual((a["eff"], b["eff"], c["eff"]), (25, 50, 100))
            self.assertEqual((b["count"], b["eff_count"], c["count"]), (19, 18 + fma, 18 + fma))
            self.assertEqual((b["checks"], b["checks_total"]), (2280, 2280))
            self.assertEqual((b["ns"]["fma"], b["runs"]), (200, [200] * 3))
            self.assertAlmostEqual(b["core_pct"], 400 / 3)
            self.assertEqual(a["native_speed"], 100)
            self.assertTrue(b["reproducible"])

    def test_process_medians(self):
        groups, _ = example()
        cpus = [e[0] for e in groups["candidate"]]
        for i, cpu in enumerate(cpus):
            for e in cpu["results"]:
                if e["test"] == "game" and e["mode"] == "arm":
                    for trial, r in enumerate(e["rows"][2:]):
                        r[0] = (i * 4 + e["process"] + 1) * 100 + trial
        res = report.summarize_times(cpus, "arm")
        self.assertEqual(res["ns"]["physics"], 653.5)
        self.assertEqual([b["physics"] for b in res["boots"]], [253.5, 653.5, 1053.5])

    def test_output_failure(self):
        groups, components = example()
        c = groups["candidate"][0][0]
        c["results"][0]["rows"][0][3] ^= 1
        c["failures"] = w.validate_rows(c["results"], True)
        r = report.reduce_rows(groups, components)[1]
        self.assertEqual(r["checks"], 2279)
        self.assertIsNone(r["speed"])
        self.assertIsNone(r["eff"])
        c["results"][4]["rows"][0][3] ^= 1
        c["failures"] = w.validate_rows(c["results"], True)
        with self.assertRaisesRegex(ValueError, "native checks failed"):
            report.reduce_rows(groups, components)
        with self.assertRaisesRegex(ValueError, "Missing"):
            w.validate_rows(c["results"][:-1], True)

    def test_unstable_accuracy(self):
        groups, components = example()
        groups["candidate"][0][1]["suite"].update(sha256="7" * 64, exact=700000)
        row = report.reduce_rows(groups, components)[1]
        self.assertFalse(row["reproducible"])
        self.assertIn("–", report.matches(row))

    def test_opcodes(self):
        ref = bytes(20 * check.COUNTS["suite"])
        old = bytearray(ref)
        new = bytearray(ref)
        old[16] = 1  # FPSR fixed
        new[20] = 1  # value regressed
        old[40] = 1
        new[40 + 16] = 1  # value fixed but still wrong FPSR
        op = next(o for o in details.transitions(old, new, ref) if o["opcode"] == "ADD")
        self.assertEqual(
            [
                op[k]
                for k in [
                    "changed",
                    "bits_gained",
                    "bits_lost",
                    "strict_gained",
                    "strict_lost",
                    "flags_only_gained",
                    "remaining_bits_diff",
                    "remaining_only_fpsr_diff",
                ]
            ],
            [3, 1, 1, 1, 1, 1, 1, 1],
        )

    def test_fpsr_only(self):
        from collections import Counter

        record = bytes(60)
        reference = bytearray(record)
        reference[19] = 8
        reference[20] = 1
        reference[39] = 8
        flags = Counter()
        self.assertEqual(details.count(record, reference, 0, 3, flags, "int", "UQADD"), (2, 1))
        self.assertEqual(flags, {("int", "UQADD", 0, 1 << 27): 1})

    def test_summary_import(self):
        groups, c = example()
        data = dict(
            rows=report.reduce_rows(groups, c),
            protocol=bench.inputs()[1],
            profile=runner.PROFILE,
            env=dict(
                cpu="sample",
                date="2000-01-01T01:00:00+00:00",
                affinity="0,1,2,3",
                os="test",
                emulator="test",
            ),
            components=c,
            order=runner.plan(c),
            tests=w.LABELS,
            guest=dict(build="sample", features=["fma"]),
        )
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            out = folder / "summary.json"
            report.save_json(out, data)
            self.assertEqual(report.load_summary(folder), data)
            for field in ("speed", "eff", "core_pct", "core", "checks_total", "checks"):
                broken = copy.deepcopy(data)
                broken["rows"][1][field] += 1
                report.save_json(out, broken)
                with self.assertRaises(ValueError, msg=field):
                    report.load_summary(out)
            for field in ("protocol", "profile"):
                report.save_json(out, dict(data, **{field: "other"}))
                with self.assertRaises(ValueError):
                    report.load_summary(out)

    def test_change_table_integrity(self):
        groups, c = example()
        rows = report.reduce_rows(groups, c)
        record = bytearray(20 * check.COUNTS["suite"])
        for i in range(3):
            record[i * 20] = 1
            record[(i + 3) * 20 + 16] = 1
        ops = details.transitions(record, record, bytes(len(record)))
        totals = {k: sum(r[k] for r in ops) for k in details.CHANGE_FIELDS[1:]}
        data = {
            "rows": rows,
            "changes": dict(before="google", after="candidate", opcodes=ops, totals=totals),
        }
        report.check_changes(data)
        for key in ("strict_net", "bits_gained", "remaining_bits_diff", "changed"):
            broken = copy.deepcopy(data)
            broken["changes"]["totals"][key] += 1
            with self.assertRaisesRegex(ValueError, "change totals"):
                report.check_changes(broken)
        data["changes"]["before"] = "candidate"
        with self.assertRaisesRegex(ValueError, "pair"):
            report.check_changes(data)

    def test_cross_isa_features(self):
        regular = report.reduce_rows(*example(True))
        no_fma = report.reduce_rows(*example(False))
        self.assertEqual(report.comparable_speed(regular[1], no_fma[1]), 100)
        self.assertIsNone(report.comparable_speed(regular[-1], no_fma[-1]))
        self.assertIsNone(report.comparable_speed(None, no_fma[1]))
        for field in ("bridge", "runner", "manifest", "id"):
            self.assertIsNone(report.comparable_speed(regular[1], dict(no_fma[1], **{field: "changed"})))

    def test_html_and_csv(self):
        s = dashboard.render([{"title": "</script><h1>extra"}])
        self.assertNotIn("</script><h1>extra", s)
        self.assertNotIn("@@REPORT_DATA@@", s)
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "cells.csv"
            report.write_csv(out, ["label"], [["=2+2"]])
            self.assertIn("'=2+2", out.read_text(encoding="utf-8-sig"))

    def test_compare_absolute_times(self):
        groups, c = example()
        a = dict(
            rows=report.reduce_rows(groups, c),
            protocol=bench.inputs()[1],
            profile=runner.PROFILE,
            env=dict(
                cpu="Host 1",
                date="2000-01-01T01:00:00+00:00",
                affinity="0,1,2,3",
                os="test",
                emulator="test",
            ),
            components=c,
            order=runner.plan(c),
            tests=w.LABELS,
            guest=dict(build="sample", features=["fma"]),
        )
        # Same ratios vs each local baseline. Every absolute time on Host 2 doubles.
        # Round-trip to detach any dictionaries shared in the original reducer.
        b = json.loads(json.dumps(a))
        b["env"]["cpu"] = "Host 2"
        for r in b["rows"]:
            for series in (r["ns"], r["paired_ns"], *r["per_boot"]):
                for k in series:
                    series[k] *= 2
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            x, y = folder / "first.json", folder / "second.json"
            report.save_json(x, a)
            with self.assertRaisesRegex(ValueError, "Same report"):
                report.compare([x, x], folder / "same")
            for changed in (False, True):
                if changed:
                    b["rows"][1]["manifest"] = b["components"]["candidate"]["manifest"] = "7" * 64
                out = folder / str(changed)
                report.save_json(y, b)
                with patch.object(runner, "log"):
                    report.compare([x, y], out)
                with (out / "comparison.csv").open(encoding="utf-8-sig") as f:
                    recs = list(csv.DictReader(f))
                self.assertEqual(recs[4]["google_pct"], "200.0")
                self.assertEqual(recs[4]["same_version_vs_m1_pct"], "" if changed else "50.0")
                self.assertEqual(recs[3]["same_version_vs_m1_pct"], "50.0")
                with patch.object(report, "markdown", return_value="new report") as current:
                    note = report.update_note(a, b)
                    current.assert_called_once_with(b, False)
                self.assertIn("| Google | 100.00% | 100.00% | 50.00% | 100.00% |", note)
                self.assertIn(
                    "| candidate | — | 200.00% | — | — |"
                    if changed
                    else "| candidate | 200.00% | 200.00% | 50.00% | 100.00% |",
                    note,
                )


if __name__ == "__main__":
    unittest.main()
