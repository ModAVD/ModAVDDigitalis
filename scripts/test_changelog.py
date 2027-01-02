"""A malformed line would stop the automatic release, so find it in the pull request."""
from pathlib import Path
import re
import unittest

import release

FOLDER = Path(__file__).resolve().parent.parent / "changelog.d"


class ChangelogTest(unittest.TestCase):
    def test_every_file_follows_the_rules(self):
        for path in sorted(FOLDER.iterdir()):
            if path.name in ("README.md", ".gitkeep"):
                continue
            with self.subTest(file=path.name):
                self.assertRegex(f"changelog.d/{path.name}", release.NAME)
                lines = path.read_text(encoding="utf-8").splitlines()
                self.assertEqual(len(lines), 2, "Chinese, then English")
                for line, limit in zip(lines, (60, 120)):
                    self.assertTrue(line.strip())
                    self.assertNotIn("--", line)
                    text = re.sub(r" ?\(ModAVD/\w+#\d+(, ?ModAVD/\w+#\d+)*\)$", "", line)
                    self.assertLessEqual(len(text), limit, line)


if __name__ == "__main__":
    unittest.main()