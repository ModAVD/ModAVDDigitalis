#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""CI-only checks of the Android coverage baseline policy."""
import unittest
import json
from pathlib import Path
import tempfile
from coverage import monotonic, rows, retirement_errors, retirement_rows, same_value, collect_receipts
from platform_health import FEATURES, REQUESTED, EXTENSIONS, feature_lines, health_errors


def good_health(path, prior=False):
    lines = []
    for feature, gfx_name in FEATURES.items():
        lines.append(f"INFO | Feature '{feature}' (121) is overridden to 'enabled'")
        lines.append(f"DEBUG | gfxstreamFeature:{gfx_name} = 1")
    original = "\n".join(lines) + "\n"
    (path / "emulator.log").write_text(original)
    def segment(index):
        for phase in ("start", "end"):
            (path / f"platform-boot-{index}-crash-{phase}.txt").write_text("")
            (path / f"platform-boot-{index}-surfaceflinger-{phase}.txt").write_text(
                "GL_EXT_foo " + " ".join(sorted(EXTENSIONS)) + "\n")
        identity = {"boot_id": f"11111111-2222-3333-4444-55555555555{index}",
                    "pids": {"surfaceflinger": "1", "system_server": "2", "zygote64": "3"}}
        return {"start": identity, "end": json.loads(json.dumps(identity)),
                "errors": [], "status": "passed",
                "guest_extensions": {"start": sorted(EXTENSIONS), "end": sorted(EXTENSIONS)}}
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
                "shard": "boot", "platform_health": good_health(boot), "gpu_requested": "software", "sdk": metadata, "vectors": [0]*5, "negative_control": "exit 1",
                "results": [row("boot:android17-x86_64", 1, 1),
                            row("program:arm64-numeric", 17, 17)]}))
            done, errors = collect_receipts(path, "fixed", declared, None)
            self.assertEqual(done, declared - {"jni:int"})
            self.assertIn("Missing receipt shard: app", errors)
            app = path / "android-fixed-app"
            app.mkdir()
            (app / "receipt.json").write_text(json.dumps({
                "shard": "app", "platform_health": good_health(app, prior=True), "gpu_requested": "software", "sdk": metadata, "results": [row("jni:int", 91, 92)]}))
            done, errors = collect_receipts(path, "fixed", declared, None)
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

    def test_row_parser_separates_named_entries(self):
        self.assertEqual(rows('{"first", DoBadTrampoline, nullptr},\n'
                              '{"second",\n WrapAs<void (*)(int, float)>},', "fixture"),
                         {"first": "DoBadTrampoline", "second": "WrapAs<void (*)(int"})
        with self.assertRaises(ValueError):
            rows('{"same", 8},\n{"same", 8},', "fixture")


if __name__ == "__main__":
    unittest.main()

