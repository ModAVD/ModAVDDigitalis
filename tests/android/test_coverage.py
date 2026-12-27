#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""CI-only checks of the Android coverage baseline policy."""
import unittest
from coverage import monotonic, rows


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

    def test_row_parser_separates_named_entries(self):
        self.assertEqual(rows('{"first", DoBadTrampoline, nullptr},\n'
                              '{"second",\n WrapAs<void (*)(int, float)>},', "fixture"),
                         {"first": "DoBadTrampoline", "second": "WrapAs<void (*)(int"})
        with self.assertRaises(ValueError):
            rows('{"same", 8},\n{"same", 8},', "fixture")


if __name__ == "__main__":
    unittest.main()

