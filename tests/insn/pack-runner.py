# SPDX-License-Identifier: Apache-2.0
"""Bundle the Linux test runner (never the Android component) and its private DSOs."""
import argparse
import hashlib
from pathlib import Path
import re
import shutil
import subprocess
import tarfile


def main(top, dest):
    host = top / "out/host/linux-x86"
    root = dest / "arm64-host-runner"
    (root / "bin").mkdir(parents=True)
    (root / "lib64").mkdir()
    runners = ("berberis_program_runner_arm64", "modavd_programs_binfmt_runner_arm64")
    pending = [(host / "bin" / runner, root / "bin" / runner) for runner in runners]
    seen = set()
    while pending:
        src, dst = pending.pop()
        if dst in seen:
            continue
        seen.add(dst)
        shutil.copy2(src, dst, follow_symlinks=True)
        elf = subprocess.check_output(["readelf", "-d", dst], text=True)
        for soname in re.findall(r"Shared library: \[([^\]]+)\]", elf):
            candidate = host / "lib64" / soname
            if candidate.is_file():
                pending.append((candidate, root / "lib64" / soname))
    bt = top / "frameworks/libs/binary_translation"
    (root / "inventory").mkdir()
    # Use the product's actual configured bytes from this exact built source,
    # not a guessed ELF matcher or a dependency on patch numbering.
    shutil.copyfile(bt / "prebuilt/system/etc/binfmt_misc/arm64_exe",
                    root / "inventory" / "binfmt-arm64-exe")
    for name in ("cpu_emulation/decoder/arm64_test/arm64_decoder_encodings.txt",
                 "cpu_emulation/decoder/arm64_test/arm64_decoder_undefined_baseline.txt",
                 "cpu_emulation/heavy_optimizer/arm64/arm64_tier_coverage.txt"):
        shutil.copyfile(bt / name, root / "inventory" / Path(name).name)
    receipts = dest / "insn-inventory"
    for name in ("tiers.txt","decode.txt","extra-words.txt"):
        shutil.copyfile(receipts / name, root / "inventory" / name)
    with (root / "SHA256SUMS").open("w") as sums:
        for path in sorted(p for p in root.rglob("*") if p.is_file() and p.name != "SHA256SUMS"):
            print(hashlib.sha256(path.read_bytes()).hexdigest(), path.relative_to(root),
                  sep="  ", file=sums)
    with tarfile.open(dest / "arm64-host-runner.tar.gz", "w:gz") as archive:
        archive.add(root, arcname=root.name)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("top", type=Path)
    parser.add_argument("dest", type=Path)
    args = parser.parse_args()
    main(args.top.resolve(), args.dest.resolve())
