from importlib.util import module_from_spec, spec_from_file_location
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest


ROOT = Path(__file__).resolve().parent.parent
SPEC = spec_from_file_location("programs_binfmt", ROOT / "tests/programs/binfmt.py")
BINFMT = module_from_spec(SPEC)
SPEC.loader.exec_module(BINFMT)

# Copied byte-for-byte (including LF) from the pinned product definition:
# translator 293807044be2ea9d714d6dd3a14dde50cddaf584,
# prebuilt/system/etc/binfmt_misc/arm64_exe. This fast check needs no kernel
# registration, ARM executable, component build, or network access.
PRODUCT_RULE = (
    rb":arm64_exe:M::\x7fELF\x02\x01\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x02\x00\xb7"
    rb"::/system/bin/berberis_program_runner_binfmt_misc_arm64:P" + b"\n"
)
MAGIC = bytes.fromhex("7f454c46 02010100 00000000 00000000 0200b7")
MASK = b"\xff" * 19


class BinfmtFixtureTest(unittest.TestCase):
    def parse(self, rule):
        with TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "inventory").mkdir()
            (root / "inventory/binfmt-arm64-exe").write_bytes(rule)
            return BINFMT.original_rule(root)

    def test_exact_pinned_product_rule(self):
        fields, magic, mask = self.parse(PRODUCT_RULE)
        self.assertEqual(fields[:4], [b"", b"arm64_exe", b"M", b""])
        self.assertEqual(fields[4], PRODUCT_RULE.split(b":")[4])
        self.assertEqual(fields[5], b"")
        self.assertEqual(fields[6],
                         b"/system/bin/berberis_program_runner_binfmt_misc_arm64")
        self.assertEqual(fields[7], b"P")
        self.assertEqual(len(magic), 19)
        self.assertEqual(magic, MAGIC)
        self.assertEqual(mask, MASK)

    def test_bad_escape(self):
        with self.assertRaisesRegex(ValueError, "Invalid pinned ARM ELF registration bytes"):
            self.parse(PRODUCT_RULE.replace(rb"\x7f", rb"\q7f", 1))

    def test_bad_flags(self):
        with self.assertRaisesRegex(ValueError, "Unexpected product ARM ELF binfmt definition"):
            self.parse(PRODUCT_RULE.replace(b":P\n", b":F\n"))

    def test_mixed_bytes_and_other_invalid_characters(self):
        self.assertEqual(BINFMT.decode_bytes(rb"Az\x00\xff !"), b"Az\x00\xff !")
        for value in (b"", b"\x00", b"\x7f", b"\xff", b":", rb"\x0", rb"\xgg", b"\\"):
            with self.subTest(value=value), self.assertRaises(ValueError):
                BINFMT.decode_bytes(value)

    def test_readback_with_implicit_or_explicit_full_mask(self):
        with TemporaryDirectory() as temporary:
            root = Path(temporary)
            launcher = root / "launcher"
            readback = root / "readback"
            base = (f"enabled\ninterpreter {launcher}\nflags: P\n"
                    f"offset 0\nmagic {MAGIC.hex()}\n")
            for suffix in ("", f"mask {MASK.hex()}\n"):
                with self.subTest(suffix=suffix):
                    readback.write_text(base + suffix, encoding="ascii")
                    self.assertEqual(
                        BINFMT.registry_matches(readback, launcher, MAGIC, MASK),
                        base + suffix)
            readback.write_text(base + f"mask {'00' * len(MASK)}\n", encoding="ascii")
            with self.assertRaisesRegex(ValueError, "differs from the pinned"):
                BINFMT.registry_matches(readback, launcher, MAGIC, MASK)


if __name__ == "__main__":
    unittest.main()

