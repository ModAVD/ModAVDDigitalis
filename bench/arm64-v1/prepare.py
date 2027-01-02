#!/usr/bin/env python3
"""Populate a checkout with the 14 test programs and two fixed QEMU outputs from #105."""

import argparse
import hashlib
import io
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
# Use the digest to select the archive layout. Local filenames may have been changed.
KITS = {
    "1bb3f7364aea580142fbc182384ba84213840a29db3df9accf785398372db603": "Digitalis-bench-v1",
    "49af36be2cbc6f5583f8f2eb5e5e706ea7aaf515158dba24bb0a95b488857770": "Digitalis-rerun-v1",
}
INPUTS = [
    f"cpu/bin/{test}-{abi}"
    for test in ("game", "pixel", "split", "mix", "bench", "coremark")
    for abi in ("aarch64", "x86_64")
] + [
    "accuracy/bin/suite",
    "accuracy/bin/fma",
    "accuracy/data/suite-qemu.bin.xz",
    "accuracy/data/fma-qemu.bin.xz",
]


def read_inputs(path):
    # Read the archive once so we always extract from the exact bytes we checked.
    with path.open("rb") as stream:
        buf = stream.read(2 * 1024 * 1024 + 1)
    folder = KITS.get(hashlib.sha256(buf).hexdigest())
    if not folder:
        raise ValueError(
            "Expected the original Digitalis-bench-v1.zip or Digitalis-rerun-v1.zip from #105"
        )
    with zipfile.ZipFile(io.BytesIO(buf)) as archive:
        return {name: archive.read(f"{folder}/{name}") for name in INPUTS}


def install(root, data):
    missing = []
    for name in INPUTS:
        target = root / name
        if target.resolve() != target:
            raise ValueError(f"Expected a plain directory and file: {name}")
        if target.exists():
            if target.read_bytes() != data[name]:
                raise ValueError(f"Existing input differs, refusing to overwrite {name}")
        else:
            missing.append(name)
    for name in missing:
        target = root / name
        target.parent.mkdir(parents=True, exist_ok=True)
        with target.open("xb") as output:
            output.write(data[name])
    return len(missing)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kit", type=Path, help="Path to a v1 benchmark or rerun ZIP")
    args = parser.parse_args()
    try:
        count = install(HERE, read_inputs(args.kit))
    except (OSError, ValueError) as e:
        parser.exit(1, str(e) + "\n")
    print(f"Checked {len(INPUTS)} v1 inputs, installed {count}. No SDK or device was accessed.")


if __name__ == "__main__":
    main()
