"""Offline tests of the optional source-checkout installer."""

import hashlib
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest.mock import patch

import prepare


class PrepareTest(unittest.TestCase):
    def setUp(self):
        workspace = tempfile.TemporaryDirectory()
        self.addCleanup(workspace.cleanup)
        self.root = Path(workspace.name).resolve()
        self.archive = self.root / "local v1.zip"
        self.inputs = {name: name.encode() for name in prepare.INPUTS}
        with zipfile.ZipFile(self.archive, "w") as z:
            for name, buf in self.inputs.items():
                z.writestr("example/" + name, buf)
            z.writestr("example/bench.py", b"not the source")
            z.writestr("example/../unwanted", b"unrelated")

    def test_only_verified_files(self):
        self.assertEqual(len(self.inputs), 16)
        with self.assertRaises(ValueError):
            prepare.read_inputs(self.archive)
        sha = hashlib.sha256(self.archive.read_bytes()).hexdigest()
        with patch.dict(prepare.KITS, {sha: "example"}):
            data = prepare.read_inputs(self.archive)
        self.assertEqual(data, self.inputs)
        self.assertEqual(prepare.install(self.root, data), 16)
        self.assertEqual(prepare.install(self.root, data), 0)
        files = {p.relative_to(self.root).as_posix() for p in self.root.rglob("*") if p.is_file()}
        self.assertEqual(files, set(self.inputs) | {self.archive.name})

    def test_existing_build_is_preserved(self):
        dest = self.root / prepare.INPUTS[-1]
        dest.parent.mkdir(parents=True)
        dest.write_bytes(b"other build")
        with self.assertRaisesRegex(ValueError, "refusing to overwrite"):
            prepare.install(self.root, self.inputs)
        self.assertEqual(dest.read_bytes(), b"other build")
        self.assertFalse((self.root / prepare.INPUTS[0]).exists())
