"""Offline tests for the record reader and device capture path. No ADB connection."""

import json
import tempfile
import unittest
from argparse import Namespace
from pathlib import Path
from unittest.mock import patch

if __package__:
    from . import check
else:
    import check


class TestAccuracy(unittest.TestCase):
    def test_groups(self):
        plan = json.loads((check.DATA / "plan.json").read_bytes())
        start = 0
        for entry in plan:
            self.assertEqual(start, entry["start"])
            lower, upper = check.SLICES[entry["kind"]]
            self.assertGreaterEqual(start, lower)
            start += entry["n"] * entry["modes"]
            self.assertLessEqual(start, upper)
        self.assertEqual(start, check.COUNTS["suite"])

    def test_errors(self):
        suite = bytearray(check.reference("suite"))
        suite[0] ^= 1
        suite[20 + 16] ^= 1
        row = check.compare("suite", suite)
        self.assertEqual(row["value"], row["total"] - 1)
        self.assertEqual(row["exact"], row["total"] - 2)
        self.assertEqual(row["groups"]["int"]["exact"], 194558)
        with self.assertRaises(ValueError):
            check.compare("suite", suite[:-1])

    def test_capture_roundtrip(self):
        folder = "/data/local/tmp/accuracy.Ab1234"
        bridge = "a" * 64
        properties = {
            "ro.dalvik.vm.native.bridge": "libberberis_arm64.so",
            "ro.build.version.sdk": "37",
            "ro.product.cpu.abi": "x86_64",
        }
        programs = {name: (check.ROOT / "bin" / name).read_bytes() for name in check.COUNTS}
        references = {name: check.reference(name) for name in check.COUNTS}
        state = {}

        def mocked(args, **kw):
            self.assertEqual(
                args[:7], ["offline", "-H", "127.0.0.1", "-P", "20049", "-s", "emulator-5556"]
            )
            action, *rest = args[7:]
            if action == "push":
                self.assertEqual(rest[-1], folder + "/")
                return ""
            if action == "pull":
                self.assertEqual(rest[0], folder + "/output")
                rest[1].write_bytes(state["buf"])
                return ""
            self.assertEqual(action, "shell")
            if rest[0] == "getprop":
                return properties.get(rest[1], "")
            if rest[0] == "sha256sum":
                if rest[1].startswith("/system/"):
                    return bridge
                if rest[1].endswith("/output"):
                    return check.sha(state["buf"])
                return check.sha(programs[Path(rest[1]).name])
            if rest[0] == "mktemp":
                return folder
            if rest[0].startswith(folder):
                name = Path(rest[0].split()[0]).name
                state["buf"] = references[name]
                return "0"
            self.assertIn(rest[0], ("rm", "rmdir", "chmod"))
            return ""

        with tempfile.TemporaryDirectory(dir=check.ROOT) as tmp:
            opts = Namespace(
                adb="offline",
                P=20049,
                s="emulator-5556",
                bridge_sha256=bridge,
                out=Path(tmp) / "record.json",
            )
            with patch.object(check.subprocess, "check_output", side_effect=mocked):
                report = check.capture(opts)
                self.assertEqual(report, check.verify(opts.out))
                opts.bridge_sha256 = "b" * 64
                with self.assertRaises(ValueError):
                    check.capture(opts)
            report["suite"]["value"] -= 1
            opts.out.write_text(json.dumps(report))
            with self.assertRaises(ValueError):
                check.verify(opts.out)


if __name__ == "__main__":
    unittest.main()
