# SPDX-License-Identifier: Apache-2.0
"""Checks of the code-rewriting cases on made-up receipts. Runs no guest."""
import argparse
from collections import Counter
import contextlib
import copy
from importlib.util import module_from_spec, spec_from_file_location
import io
import json
from pathlib import Path
import re
import shutil
import struct
import tempfile
import unittest


ROOT = Path(__file__).resolve().parent.parent
PROGRAMS = ROOT / "tests/programs"
CATEGORY = "threads-process-memory-order"
SPEC = json.loads((PROGRAMS / "expectations.json").read_text(encoding="utf-8"))
SOURCE = (PROGRAMS / "smc_cases.h").read_text(encoding="utf-8")
PID = 4321
# Every observation is scheduled on purpose: a lost one must not go unnoticed.
COUNTS = {"smc-ic-ivau-only": 10, "smc-ic-ivau-cross-line": 17, "smc-ic-ivau-one-immediate": 10,
          "smc-ic-ivau-hot-loop": 15, "smc-ic-ivau-other-thread": 107, "smc-worker-rewrite": 20,
          "smc-worker-rewrite-clone3": 20, "smc-munmap-remap": 29}


def load_check():
    spec = spec_from_file_location("smc_check", PROGRAMS / "check.py")
    module = module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def smc_spec():
    """The committed cases of this group alone, unchanged."""
    return {"cases": {n: c for n, c in SPEC["cases"].items() if n.startswith("smc-")},
            "records": [r for r in SPEC["records"] if r["group"].startswith("smc-")],
            "required_smc_proofs": SPEC["required_smc_proofs"], "heavy_groups": []}


def key(row):
    return row["nr"], row["case"], row["thread"], row["round"]


class CodeRewritingCases(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.check = load_check()
        # The comparator reads its lists next to itself. Use copies here, with
        # no known failures, so that nothing committed can hide a mismatch.
        self.check.HERE = self.root
        for name in ("features.txt", "syscall-subitems.json"):
            shutil.copyfile(PROGRAMS / name, self.root / name)
        self.known("")
        self.spec = smc_spec()
        numbers = {row["syscall"]: row["nr"] for row in self.spec["records"]}
        catalog = json.loads((self.root / "syscall-subitems.json").read_text(encoding="utf-8"))
        names = sorted(set(catalog) | set(numbers))
        self.write("inventory.json", [
            {"name": name, "nr": numbers.get(name, 10000 + i), "status": "supported"}
            for i, name in enumerate(names)])
        self.write("spec.json", self.spec)

    def write(self, name, value):
        (self.root / name).write_text(json.dumps(value), encoding="utf-8")

    def known(self, text):
        (self.root / "known-failures.txt").write_text(text, encoding="utf-8")

    def oracle(self, name, mode):
        """What a correct run of the harness would have recorded."""
        tier = self.check.SMC_TIERS[mode]
        values, gates = {"pid": PID}, []
        requirement = self.spec["required_smc_proofs"][name]
        for number, length in enumerate(requirement["gates"], 1):
            address = 0x7f0000001040 + (0x100000 * number if requirement.get("distinct_addresses") else 0)
            values[f"smc-gate-{number}-address"] = address
            line = f"0x40001000 0x80 _{tier}_{address:#x}+{length}" if tier else None
            gates.append({"address": address, "length": length, "installed": line,
                          "index": 5 * number if tier else None, "released": 5 * number + 1 if tier else 0})
        return {"values": values, "smc-mode": mode, "smc-proof": {"pid": PID, "gates": gates}}

    def rows(self, name, oracle):
        """The scheduled observations of a case in order, with accepted values."""
        values = {}
        for row in (r for r in self.spec["records"] if r["group"] == name):
            wanted = row["expected"]
            if isinstance(wanted, dict):
                (kind, value), = wanted.items()
                wanted = {"range": lambda: value[0] + 4400,
                          "host_value": lambda: oracle["values"][value],
                          "relation": lambda: values[tuple(value["record"])]}[kind]()
            values[key(row)] = wanted
        return values

    def receipts(self, directory, mode, change=None):
        out = self.root / directory
        shutil.rmtree(out, ignore_errors=True)
        out.mkdir()
        index = {}
        for name, case in self.spec["cases"].items():
            oracle = self.oracle(name, mode)
            values = self.rows(name, oracle)
            entry = {"argument": case["argument"], "returncode": 37, "execution_error": None,
                     "oracle": oracle, "timeout_state": None}
            if change:
                change(name, entry, values)
            (out / f"{name}.bin").write_bytes(b"".join(
                struct.pack("<IIqII", nr, number, value, thread, rnd)
                for (nr, number, thread, rnd), value in values.items()))
            index[name] = entry
        (out / "index.json").write_text(json.dumps(index), encoding="utf-8")
        return out

    def compare(self, mode, change=None):
        native = self.receipts("native", "native")
        actual = self.receipts("actual", mode, change)
        errors = io.StringIO()
        with contextlib.redirect_stderr(errors), contextlib.redirect_stdout(io.StringIO()):
            status = self.check.compare(argparse.Namespace(
                spec=self.root / "spec.json", inventory=self.root / "inventory.json",
                native=native, actual=actual, mode=mode, category=None, result=self.root / "result.json",
                mutate_label=None, mutate_value=-1, mutate_exit=None))
        return status, errors.getvalue()

    def test_cases_shard_and_counts(self):
        self.assertEqual(set(self.spec["cases"]), set(COUNTS))
        self.assertEqual({case["category"] for case in self.spec["cases"].values()}, {CATEGORY})
        self.assertEqual(Counter(row["group"] for row in self.spec["records"]), COUNTS)
        self.assertEqual(len({row["label"] for row in self.spec["records"]}), sum(COUNTS.values()))
        for name in COUNTS:
            self.assertEqual(SOURCE.count(f'"{name}"'), 1, name)

    def test_coverage_names(self):
        pending = self.check.read_names(PROGRAMS / "not-yet-tested.txt")
        covered = {item for case in self.spec["cases"].values() for item in case["covers"]}
        self.assertEqual(len(covered), len(COUNTS))
        self.assertLessEqual(covered, self.check.read_names(PROGRAMS / "features.txt"))
        self.assertFalse(covered & pending)
        # Another case measures this one, see last_memory_cases.h.
        self.assertNotIn("smc/concurrent-patch-execute", covered)

    def test_no_system_call_between_a_rewrite_and_its_calls(self):
        for name in ("mprotect", "mremap", "madvise"):
            self.assertNotIn(f"SYS({name}", SOURCE)
        for name in ("ivau_only", "cross_line", "one_immediate", "hot_loop"):
            body = re.search(rf"static void check_smc_{name}\(void\) \{{\n(.*?)\n\}}\n", SOURCE, re.S)[1]
            # The only direct one is the munmap of the page at the very end.
            self.assertEqual(body.count("SYS("), 1, name)
            self.assertIn("SYS(munmap", body.splitlines()[-1])
            for part in body.split("smc_gate(")[1:]:
                rewritten = part.split("smc_publish(", 1)[1].split("smc_record_new", 1)[0]
                self.assertNotRegex(rewritten, r"\bREC|SYS\(", name)

    def test_complete_receipts_pass_in_every_mode(self):
        for mode in self.check.MODES:
            with self.subTest(mode=mode):
                self.assertEqual(self.compare(mode), (0, ""))

    def test_ic_ivau_that_does_nothing_is_refused(self):
        """The value from before a rewrite is a mismatch at every stale record."""
        labels = {(row["group"], *key(row)): row["label"] for row in self.spec["records"]}
        for name, proof in self.spec["required_smc_proofs"].items():
            for stale in proof["stale"]:
                record = tuple(stale["record"])

                def old_value(group, entry, values):
                    if group == name:
                        self.assertNotEqual(values[record], stale["value"])
                        values[record] = stale["value"]
                with self.subTest(case=name, record=record):
                    status, errors = self.compare("two-gear", old_value)
                    self.assertEqual(status, 1)
                    self.assertEqual(errors.count("MISMATCH"), 1)
                    self.assertIn(f"two-gear {labels[(name, *record)]}: expected ", errors)
                    self.assertIn(f"actual {stale['value']}\n", errors)

    def test_case_that_accepts_a_stale_value_is_refused(self):
        self.spec = copy.deepcopy(self.spec)
        stale = self.spec["required_smc_proofs"]["smc-ic-ivau-only"]["stale"][0]
        stale["value"] = 29
        self.write("spec.json", self.spec)
        with self.assertRaisesRegex(ValueError, "cannot tell a stale translation"):
            self.check.expected_spec(self.root / "spec.json", self.root / "inventory.json")

    def test_missing_requirement_is_refused(self):
        del self.spec["required_smc_proofs"]
        self.write("spec.json", self.spec)
        with self.assertRaisesRegex(ValueError, "installed-code proof"):
            self.check.expected_spec(self.root / "spec.json", self.root / "inventory.json")

    def test_reviewed_requirement_cannot_be_weakened(self):
        self.write("changes.json", {"changes": []})
        current = copy.deepcopy(self.spec)
        current["required_smc_proofs"]["smc-ic-ivau-hot-loop"]["gates"].pop()
        self.write("current.json", current)
        with contextlib.redirect_stdout(io.StringIO()):
            failures = self.check.observation_regressions(
                self.root / "spec.json", self.root / "current.json",
                self.root / "changes.json", self.root / "changes.json")
        self.assertEqual(failures, ["Baseline code-rewriting proof requirement removed or changed"])

    def test_missing_proof_is_red(self):
        for mode in ("lite-translate-or-interpret", "two-gear"):
            def no_installed_code(name, entry, values):
                if name == "smc-ic-ivau-only":
                    entry["oracle"]["smc-proof"]["gates"][0]["installed"] = None
            with self.subTest(mode=mode):
                status, errors = self.compare(mode, no_installed_code)
                self.assertEqual(status, 1)
                self.assertEqual(errors, f"MISMATCH {mode} smc-ic-ivau-only: no installed-code proof "
                                         "of this mode's own tier before the rewrite\n")

    def test_proof_wants_the_tier_the_span_and_a_new_translation(self):
        name = "smc-ic-ivau-hot-loop"
        requirement = self.spec["required_smc_proofs"][name]
        for mode, other in (("two-gear", "lite"), ("lite-translate-or-interpret", "heavy")):
            tier = self.check.SMC_TIERS[mode]
            changes = {
                "the other tier": lambda p: p["gates"][0].update(
                    installed=p["gates"][0]["installed"].replace(tier, other)),
                "a shorter region": lambda p: p["gates"][0].update(
                    installed=p["gates"][0]["installed"].replace("+12", "+8")),
                "the old translation again": lambda p: p["gates"][1].update(index=5),
                "one gate only": lambda p: p["gates"].pop(),
                "another process": lambda p: p.update(pid=PID + 1),
                "another address": lambda p: p["gates"][0].update(address=0x7f0000001080)}
            self.assertTrue(self.check.has_smc_proof(self.oracle(name, mode), mode, requirement))
            for text, change in changes.items():
                with self.subTest(mode=mode, change=text):
                    oracle = self.oracle(name, mode)
                    change(oracle["smc-proof"])
                    self.assertFalse(self.check.has_smc_proof(oracle, mode, requirement))
        self.assertFalse(self.check.has_smc_proof(self.oracle(name, "native"), "two-gear", requirement))
        self.assertFalse(self.check.has_smc_proof(None, "two-gear", requirement))

    def test_translation_of_an_earlier_mapping_is_refused(self):
        """Other code ran at the first address after the first gate was released."""
        name = "smc-munmap-remap"
        requirement = self.spec["required_smc_proofs"][name]
        for mode in ("lite-translate-or-interpret", "two-gear"):
            tier = self.check.SMC_TIERS[mode]
            with self.subTest(mode=mode):
                oracle = self.oracle(name, mode)
                self.assertTrue(self.check.has_smc_proof(oracle, mode, requirement))
                first, second = oracle["smc-proof"]["gates"]
                # A longer region at the old address does not cover the new one.
                second["installed"] = f"0x40001000 0x80 _{tier}_{first['address']:#x}+12"
                self.assertFalse(self.check.has_smc_proof(oracle, mode, requirement))
                # Nor may the file code be put back to the old address, where it would.
                second["address"] = first["address"]
                oracle["values"]["smc-gate-2-address"] = first["address"]
                self.assertTrue(self.check.installed_line(
                    second["installed"], tier, second["address"], second["address"] + 8))
                self.assertFalse(self.check.has_smc_proof(oracle, mode, requirement))
        mapped = {row["round"]: row["expected"] for row in self.spec["records"]
                  if (row["group"], row["nr"], row["case"]) == (name, 222, 505)}
        self.assertEqual(mapped[1], mapped[2])
        self.assertEqual(mapped[3], mapped[4])
        self.assertNotEqual(mapped[1], mapped[3])

    def test_partial_lite_region_counts_and_other_names_do_not(self):
        covers = self.check.installed_line
        self.assertTrue(covers("0x1 0x2 _lite_range_0x1000+16", "lite", 0x1004, 0x1010))
        self.assertTrue(covers("0x1 0x2 e (deleted)_heavy_0x1000+16", "heavy", 0x1000, 0x1010))
        self.assertFalse(covers("0x1 0x2 _lite_0x1000+16", "lite", 0x1004, 0x1014))
        self.assertFalse(covers("0x1 0x2 _elite_0x1000+16", "lite", 0x1000, 0x1010))
        self.assertFalse(covers(None, "lite", 0x1000, 0x1010))

    def stall(self, name, last, error="timeout after 20s"):
        """Stop one case after the record `last`, as the harness would see it."""
        def change(group, entry, values):
            if group == name:
                order = list(values)
                for record in order[order.index(last) + 1:]:
                    del values[record]
                entry.update(returncode=None, execution_error=error, timeout_state={"pid": PID})
        return change

    def test_stopped_worker_is_located_and_can_be_compared_exactly(self):
        name, mode, last = "smc-worker-rewrite-clone3", "two-gear", (93, 536, 1, 0)
        change = self.stall(name, last)
        status, errors = self.compare(mode, change)
        self.assertEqual(status, 1)
        observed = "stalled:20s@93.536.1.0"
        rows = [row for row in self.spec["records"] if row["group"] == name]
        missing = rows[[key(row) for row in rows].index(last) + 1:]
        self.assertEqual(len(missing), 5)
        for row in missing:
            self.assertIn(f"MISMATCH {mode} {row['label']}: expected {row['expected']}, actual {observed}\n",
                          errors)

        def registry(text):
            return "".join(f"{row['label']} {mode} {row['expected']} {text} made-up entry\n" for row in missing)
        self.known(registry(observed))
        self.assertEqual(self.compare(mode, change), (0, ""))
        report = json.loads((self.root / "result.json").read_text(encoding="utf-8"))
        self.assertEqual(report["groups"][name]["stage_timeout"],
                         {"observed": observed, "completed": 15, "scheduled": 20})
        self.assertEqual(Counter(row["status"] for row in report["records"]),
                         {"value checked": sum(COUNTS.values()) - 5, "known wrong": 5})
        # Stopping one step earlier, another deadline or finishing is not the same result.
        self.assertEqual(self.compare(mode, self.stall(name, (222, 535, 1, 0)))[0], 1)
        self.assertEqual(self.compare(mode, self.stall(name, last, "timeout after 30s"))[0], 1)
        self.assertEqual(self.compare(mode)[0], 1)
        self.known(registry("stalled:20s@93.532.0.0"))
        self.assertEqual(self.compare(mode, change)[0], 1)

    def test_only_an_exact_beginning_of_the_order_is_located(self):
        name, last = "smc-worker-rewrite", (222, 533, 1, 0)

        def lost_record(group, entry, values):
            self.stall(name, last)(group, entry, values)
            if group == name:
                del values[(222, 532, 1, 0)]
        status, errors = self.compare("interpret-only", lost_record)
        self.assertEqual(status, 1)
        self.assertNotIn("stalled:", errors)
        self.assertIn("timeout after 20s", errors)


if __name__ == "__main__":
    unittest.main()
