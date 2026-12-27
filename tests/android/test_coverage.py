#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""CI-only checks of the Android coverage baseline policy."""
import unittest
import json
from pathlib import Path
import tempfile
from coverage import monotonic, rows, retirement_errors, retirement_rows, same_value, collect_receipts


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

    def test_device_scenario_cannot_disappear(self):
        self.assertEqual(monotonic(set(), set(), set(), set(), set(), {"jni:attach"})[2],
                         {"jni:attach"})

    def test_retirement_requires_actual_removed_item_and_reason(self):
        older = {"old", "remaining"}
        required = {"remaining"}
        self.assertEqual(retirement_errors(required, {}, older, {})[0], {"old"})
        retired = retirement_rows("old\tupstream removed symbol\n", "fixture")
        self.assertFalse(any(retirement_errors(required, retired, older, {})))
        self.assertEqual(retirement_errors(older, retired, older, {})[2], {"old"})
        self.assertEqual(retirement_errors(required, {"invented": "no"}, older, {})[1],
                         {"invented"})
        self.assertEqual(retirement_errors(required, {}, required, retired)[3], {"old"})
        with self.assertRaises(ValueError):
            retirement_rows("old\t\n", "fixture")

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
                "shard": "boot", "gpu_requested": "swiftshader_indirect", "sdk": metadata, "vectors": [0]*5, "negative_control": "exit 1",
                "results": [row("boot:android17-x86_64", 1, 1),
                            row("program:arm64-numeric", 17, 17)]}))
            done, errors = collect_receipts(path, "fixed", declared, None)
            self.assertEqual(done, declared - {"jni:int"})
            self.assertIn("Missing receipt shard: app", errors)
            app = path / "android-fixed-app"
            app.mkdir()
            (app / "receipt.json").write_text(json.dumps({
                "shard": "app", "gpu_requested": "software", "sdk": metadata, "results": [row("jni:int", 91, 92)]}))
            done, errors = collect_receipts(path, "fixed", declared, None)
            self.assertNotIn("jni:int", done)
            self.assertIn("Value mismatch: jni:int", errors)


    def test_row_parser_separates_named_entries(self):
        self.assertEqual(rows('{"first", DoBadTrampoline, nullptr},\n'
                              '{"second",\n WrapAs<void (*)(int, float)>},', "fixture"),
                         {"first": "DoBadTrampoline", "second": "WrapAs<void (*)(int"})
        with self.assertRaises(ValueError):
            rows('{"same", 8},\n{"same", 8},', "fixture")


if __name__ == "__main__":
    unittest.main()

