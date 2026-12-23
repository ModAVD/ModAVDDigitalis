"""Write the notes and checksums of an already validated release."""

import argparse
import hashlib
from pathlib import Path
import re
import subprocess
import sys

KINDS = {
    "feat": ("新增", "Added"),
    "fix": ("修复", "Fixed"),
    "change": ("变更", "Changed"),
    "remove": ("移除", "Removed"),
}
NAME = re.compile(r"changelog\.d/[^/]+\.(feat|fix|change|remove)\.md")


def git(*args):
    return subprocess.check_output(["git", *args]).decode("utf-8")


def fragments(ref):
    listed = git("ls-tree", "-r", "--name-only", "-z", ref, "--", "changelog.d/").split("\0")
    return {name for name in listed if NAME.fullmatch(name)}


def notes(previous):
    groups = {kind: [] for kind in KINDS}
    for path in sorted(fragments("HEAD") - (fragments(previous) if previous else set())):
        lines = git("show", f"HEAD:{path}").splitlines()
        if len(lines) != 2 or not all(line.strip() for line in lines):
            raise ValueError(f"{path}: expected two lines, Chinese then English")
        groups[NAME.fullmatch(path)[1]].append(lines)
    if not any(groups.values()):
        return "无用户可见改动 / No user-visible changes\n"
    parts = []
    for i, title in enumerate(("简体中文", "English")):
        parts.append(f"## {title}")
        parts += [f"### {labels[i]}\n\n" + "\n".join(f"- {entry[i]}" for entry in groups[kind])
                  for kind, labels in KINDS.items() if groups[kind]]
    return "\n\n".join(parts) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", required=True)
    parser.add_argument("--previous", default="")
    parser.add_argument("--assets", type=Path, required=True)
    parser.add_argument("--notes", type=Path, required=True)
    args = parser.parse_args()
    try:
        name = f"modavd-digitalis-{args.version}.zip"
        if [p.name for p in args.assets.iterdir()] != [name]:
            raise ValueError(f"Expected only {name}; is VERSION the same as the tag?")
        digest = hashlib.sha256((args.assets / name).read_bytes()).hexdigest()
        args.notes.write_text(notes(args.previous), encoding="utf-8", newline="\n")
        (args.assets / "SHA256SUMS.txt").write_bytes(f"{digest}  {name}\n".encode("ascii"))
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        sys.exit(f"release: {error}")


if __name__ == "__main__":
    main()
