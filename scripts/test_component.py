from contextlib import redirect_stdout
import hashlib
import importlib.util
import io
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock
import zipfile

ROOT = Path(__file__).resolve().parent.parent
spec = importlib.util.spec_from_file_location("component", ROOT / "scripts/component.py")
component = importlib.util.module_from_spec(spec)
spec.loader.exec_module(component)


class RepositoryTest(unittest.TestCase):
    def test_pins_patches_and_hash_list(self):
        component.read_upstream()
        self.assertTrue(component.patches())
        rows = component.read_sums((ROOT / "SHA256SUMS").read_bytes())
        self.assertEqual(len(rows), 74)
        self.assertIn("system/lib64/libberberis_arm64.so", rows)
        self.assertIn("system/bin/berberis_program_runner_binfmt_misc_arm64", rows)


class BundleTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.dir = Path(temp.name)
        self.bundle = self.dir / "bundle"
        rows = []
        for name in ("system/bin/runner", "system/lib64/a.so"):
            path = self.bundle / name
            path.parent.mkdir(parents=True)
            path.write_bytes(name.encode())
            rows.append(f"{hashlib.sha256(name.encode()).hexdigest()}  {name}\n")
        self.sums = "".join(rows).encode()
        (self.bundle / "SHA256SUMS").write_bytes(self.sums)
        for name in component.EXTRA:
            (self.bundle / name).write_bytes(b"x")

    def test_same_input_gives_the_same_zip(self):
        names = component.check_bundle(self.bundle)
        version = (ROOT / "VERSION").read_text(encoding="ascii").strip()
        for target in ("1.zip", "2.zip"):
            component.pack(self.bundle, names, self.dir / target, version)
        self.assertEqual((self.dir / "1.zip").read_bytes(), (self.dir / "2.zip").read_bytes())
        with zipfile.ZipFile(self.dir / "1.zip") as archive:
            manifest = archive.read("MANIFEST.txt").decode("ascii").splitlines()
            self.assertEqual(manifest, ["x", f"modavd-version:         {version}",
                                        f"modavd-patch-count:     {len(component.patches())}"])
            self.assertEqual((self.bundle / "MANIFEST.txt").read_bytes(), b"x")
            self.assertEqual(archive.read("SHA256SUMS"), self.sums)
            self.assertEqual(sorted(archive.namelist()), sorted([*names, *component.EXTRA, "NOTICE", "SHA256SUMS"]))

    def test_rejects_a_build_that_differs_from_the_pins(self):
        component.compare(self.bundle, self.sums)
        with self.assertRaisesRegex(ValueError, "a.so"):
            component.compare(self.bundle, self.sums.replace(b"  system/lib64/a.so", b"  system/lib64/b.so"))
        with self.assertRaisesRegex(ValueError, "file order"):
            component.compare(self.bundle, b"".join(reversed(self.sums.splitlines(keepends=True))))

    def test_repack_replaces_the_old_version_and_count(self):
        old = b"branch: android17\r\nmodavd-version: 0.1.2\r\nmodavd-patch-count: 9\r\n"
        (self.bundle / "MANIFEST.txt").write_bytes(old)
        component.pack(self.bundle, component.check_bundle(self.bundle), self.dir / "new.zip", "1.2.3")
        with zipfile.ZipFile(self.dir / "new.zip") as archive:
            lines = archive.read("MANIFEST.txt").decode("ascii").splitlines()
            self.assertEqual(lines, ["branch: android17", "modavd-version:         1.2.3",
                                     f"modavd-patch-count:     {len(component.patches())}"])

    def test_packs_a_build_that_differs_from_the_pins_under_another_name(self):
        root, out, output = self.dir / "root", self.dir / "out", self.dir / "output"
        root.mkdir()
        (root / "VERSION").write_text("1.2.3\n", encoding="ascii")
        (root / "NOTICE").write_bytes(b"x")
        bundle = str(self.bundle)
        for pinned, name, flag in ((self.sums, "modavd-digitalis-1.2.3.zip", "true"),
                                   (b"0" * 64 + self.sums[64:], "modavd-digitalis-1.2.3-unpinned.zip", "false")):
            (root / "SHA256SUMS").write_bytes(pinned)
            output.write_bytes(b"")
            with self.subTest(flag=flag), mock.patch.object(component, "ROOT", root), redirect_stdout(io.StringIO()):
                with mock.patch.object(sys, "argv", ["component.py", "pack", bundle, str(out), "--output", str(output)]):
                    component.main()
                self.assertTrue((out / name).is_file())
                with zipfile.ZipFile(out / name) as archive:
                    self.assertIn(b"modavd-version:         1.2.3\n", archive.read("MANIFEST.txt"))
                self.assertEqual(output.read_bytes(), f"pinned={flag}\n".encode())
                with mock.patch.object(sys, "argv", ["component.py", "compare", bundle]):
                    if flag == "true":
                        component.main()
                    else:
                        with self.assertRaisesRegex(SystemExit, "differs from the pinned"):
                            component.main()
        self.assertEqual(*(path.read_bytes() for path in out.iterdir()))

    def test_rejects_changed_and_unlisted_files(self):
        (self.bundle / "system/lib64/a.so").write_bytes(b"changed")
        with self.assertRaisesRegex(ValueError, "own SHA256SUMS"):
            component.check_bundle(self.bundle)
        (self.bundle / "system/extra").write_bytes(b"x")
        with self.assertRaisesRegex(ValueError, "system/extra"):
            component.check_bundle(self.bundle)

    def test_rejects_unsafe_hash_lists(self):
        for bad in (b"", b"0" * 64 + b"  system/../x\n", b"0" * 64 + b"  /etc/x\n", self.sums * 2, self.sums[:-1]):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                component.read_sums(bad)


if __name__ == "__main__":
    unittest.main()
