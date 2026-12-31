# SPDX-License-Identifier: Apache-2.0
"""Checks of the s2 cases on made-up receipts and files. Runs no guest."""
import argparse
import contextlib
from importlib.util import module_from_spec, spec_from_file_location
import io
import json
from pathlib import Path
import shutil
import struct
import tempfile
import unittest


ROOT = Path(__file__).resolve().parent.parent
PROGRAMS = ROOT / "tests/programs"
SPEC = json.loads((PROGRAMS / "expectations.json").read_text(encoding="utf-8"))
JUMPS = ("s2-handler-jump-out", "s2-syscall-jump-out", "s2-fault-jump-out")
SIGNATURE = "s2-altered-signature"
PID = 4321
POINTER, SIGNED, BIT = 0x420100, 0x2a000000420100, 1 << 54


def load(name):
    spec = spec_from_file_location("s2_test_" + name, PROGRAMS / (name + ".py"))
    module = module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


FIXTURE = load("s2_fixture")


def key(row):
    return row["nr"], row["case"], row["thread"], row["round"]


def signature(declared=1, altered=SIGNED ^ BIT, result=SIGNED ^ BIT, traps=0):
    values = {"declared": declared, "pointer": POINTER, "signed": SIGNED, "altered": altered,
              "result": result, "traps": traps}
    return dict(values, outcome=FIXTURE.signature_outcome(values), judged=bool(declared))


class S2Judgements(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.check = load("check")
        # The comparator reads its lists and helpers next to itself. Use copies
        # with no known failures, so that nothing committed can hide a mismatch.
        self.check.HERE = self.root
        for name in ("features.txt", "syscall-subitems.json", "d13_negative.py", "s2_fixture.py"):
            shutil.copyfile(PROGRAMS / name, self.root / name)
        self.known("")
        self.spec = {"cases": {name: SPEC["cases"][name] for name in (*JUMPS, SIGNATURE)},
                     "records": [row for row in SPEC["records"] if row["group"] in (*JUMPS, SIGNATURE)],
                     "heavy_groups": []}
        numbers = {row["syscall"]: row["nr"] for row in self.spec["records"]}
        catalog = json.loads((self.root / "syscall-subitems.json").read_text(encoding="utf-8"))
        self.write("inventory.json", [
            {"name": name, "nr": numbers.get(name, 10000 + i), "status": "supported"}
            for i, name in enumerate(sorted(set(catalog) | set(numbers)))])
        self.write("spec.json", self.spec)
        self.controls = self.check.d13_module().CONTROLS

    def write(self, name, value):
        (self.root / name).write_text(json.dumps(value), encoding="utf-8")

    def known(self, text):
        (self.root / "known-failures.txt").write_text(text, encoding="utf-8")

    def rows(self, name):
        return [row for row in self.spec["records"] if row["group"] == name]

    def receipts(self, directory, native, change=None):
        out = self.root / directory
        shutil.rmtree(out, ignore_errors=True)
        out.mkdir()
        index = {}

        def save(file, values):
            (out / file).write_bytes(b"".join(
                struct.pack("<IIqII", nr, number, value, thread, rnd)
                for (nr, number, thread, rnd), value in values.items()))
        for name, case in self.spec["cases"].items():
            values = {key(row): row["expected"] for row in self.rows(name)}
            entry = {"argument": case["argument"], "returncode": 37, "execution_error": None,
                     "oracle": {"values": {"pid": PID}}, "timeout_state": None,
                     "s2": signature(int(native)) if name == SIGNATURE else {"started_jumps": 3000}}
            if native:
                *place, bad = self.controls[name]
                save(name + ".negative.bin", {**values, tuple(place): bad})
                entry["d13_negative"] = {
                    "returncode": 37, "error": None, "oracle": entry["oracle"],
                    "s2": signature(altered=SIGNED, result=POINTER) if name == SIGNATURE else None}
            if change:
                change(name, entry, values)
            save(name + ".bin", values)
            index[name] = entry
        (out / "index.json").write_text(json.dumps(index), encoding="utf-8")
        return out

    def compare(self, change=None, native_change=None, mode="two-gear"):
        native = self.receipts("native", True, native_change)
        actual = self.receipts("actual", False, change)
        errors = io.StringIO()
        with contextlib.redirect_stderr(errors), contextlib.redirect_stdout(io.StringIO()):
            status = self.check.compare(argparse.Namespace(
                spec=self.root / "spec.json", inventory=self.root / "inventory.json",
                native=native, actual=actual, mode=mode, category=None, result=self.root / "result.json",
                mutate_label=None, mutate_value=-1, mutate_exit=None))
        return status, errors.getvalue()

    def test_complete_receipts_pass_in_every_mode(self):
        for mode in self.check.MODES:
            with self.subTest(mode=mode):
                self.assertEqual(self.compare(mode=mode), (0, ""))

    def stop(self, jump, last, **fields):
        """End the case `jump` after the record `last`."""
        def change(name, entry, values):
            if name == jump:
                order = list(values)
                for record in order[order.index(last) + 1:]:
                    del values[record]
                entry.update(fields)
        return change

    def test_the_place_of_an_early_end_is_exact(self):
        for jump, nr in zip(JUMPS, (131, 131, 134)):
            with self.subTest(jump=jump):
                self.check_early_end(jump, nr)

    def check_early_end(self, jump, nr):
        last = (nr, 820, 0, 4)
        crashed = {"returncode": -11}
        stalled = {"returncode": None, "execution_error": "timeout after 60s", "timeout_state": {"pid": PID}}
        order = [key(row) for row in self.rows(jump)]
        missing = self.rows(jump)[order.index(last) + 1:]
        self.assertEqual(len(missing), 5)
        for fields, observed in ((crashed, f"crashed:11@{nr}.820.0.4"),
                                 (stalled, f"stalled:60s@{nr}.820.0.4")):
            with self.subTest(observed=observed):
                self.known("")
                status, errors = self.compare(self.stop(jump, last, **fields))
                self.assertEqual(status, 1)
                for row in missing:
                    self.assertIn(f"MISMATCH two-gear {row['label']}: expected {row['expected']}, "
                                  f"actual {observed}\n", errors)
                self.known("".join(f"{row['label']} two-gear {row['expected']} {observed} made-up entry\n"
                                   for row in missing))
                self.assertEqual(self.compare(self.stop(jump, last, **fields)), (0, ""))
                # Neither another place nor a complete run is the same result.
                self.assertEqual(self.compare(self.stop(jump, (nr, 820, 0, 3), **fields))[0], 1)
                self.assertEqual(self.compare()[0], 1)

    def test_other_cases_have_no_place(self):
        group = {"argument": SIGNATURE, "rows": [], "timeout": None}
        self.assertIsNone(self.check.stage_timeout(self.root / "none", {"returncode": -11}, group))

    def test_an_altered_signature_is_judged_where_it_is_declared(self):
        def result(**values):
            def change(name, entry, _):
                if name == SIGNATURE:
                    entry["s2"] = signature(**values)
            return change
        accepted = "an altered signature was accepted"
        # Physical ARM has to refuse, by a trap or by another pointer.
        self.assertEqual(self.compare(native_change=result(traps=4)), (0, ""))
        status, errors = self.compare(native_change=result(result=POINTER))
        self.assertEqual(status, 1)
        self.assertIn(f"MISMATCH native {SIGNATURE}: {accepted}\n", errors)
        self.assertEqual(self.compare(native_change=result(declared=0))[0], 1)
        # The guest declares nothing. Once it does, it is judged in the same way.
        self.assertEqual(self.compare(result(declared=0, result=POINTER)), (0, ""))
        status, errors = self.compare(result(declared=1, result=POINTER))
        self.assertEqual(status, 1)
        self.assertIn(f"MISMATCH two-gear {SIGNATURE}: {accepted}\n", errors)

        def lost(name, entry, _):
            if name == SIGNATURE:
                entry["s2"] = {"error": "missing"}
        self.assertEqual(self.compare(lost)[0], 1)

        def control(name, entry, _):
            if name == SIGNATURE:
                entry["d13_negative"]["s2"] = signature()
        self.assertEqual(self.compare(native_change=control)[0], 1)


class S2Files(unittest.TestCase):
    def program(self, offset, size):
        segments = [(1, 5, 0, 0x400000, 0x400000, 0x300, 0x300, 65536),
                    (1, 6, offset, 0x41ffe8, 0x41ffe8, 0, 196608, 65536)]
        head = FIXTURE.EHDR.pack(b"\x7fELF\x02\x01\x01".ljust(16, b"\0"), 2, 183, 1, 0x400200, 64, 0, 0,
                                 64, 56, len(segments), 0, 0, 0)
        return (head + b"".join(FIXTURE.PHDR.pack(*s) for s in segments)).ljust(size, b"\0")

    def test_empty_segment_goes_behind_the_file(self):
        for size in (0x14a0, 65536):
            data = self.program(0x300, size)
            with self.assertRaises(ValueError):
                FIXTURE.check_zero_filesz(data)
            placed = FIXTURE.place_zero_filesz(data)
            self.assertEqual(len(placed), size)
            _, segment = FIXTURE.zero_filesz_segment(placed)
            self.assertGreater(segment[2], size)
            self.assertEqual(segment[2] % 65536, 0xffe8)
            self.assertEqual(segment[3:], (0x41ffe8, 0x41ffe8, 0, 196608, 65536))

    def test_segment_page_has_other_bytes_behind_the_segment(self):
        for page in (4096, 65536):
            data = FIXTURE.shared_object(page)
            self.assertEqual(len(data), 2 * page)
            (_, segment), = FIXTURE.program_headers(data)
            self.assertEqual((segment[2], segment[5]), (page, 0x200))
            self.assertGreater(segment[6], page)
            self.assertEqual(data[0x1ff], 0)
            self.assertEqual((data[page], data[page + 0x1ff], data[page + 0x200], data[-1]),
                             (0x5a, 0x5a, 0xe7, 0xe7))


if __name__ == "__main__":
    unittest.main()
