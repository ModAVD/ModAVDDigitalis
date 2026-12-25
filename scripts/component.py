"""Check a Digitalis build against the pinned hashes and pack the component."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
import zipfile

ROOT = Path(__file__).resolve().parent.parent
LINE = re.compile(r"([0-9a-f]{64})  (system/[A-Za-z0-9_@.+/-]+)")
EXTRA = ("LICENSE", "MANIFEST.txt", "SOURCES.json")
COMMIT = re.compile(r"[0-9a-f]{40}")
NATIVE_BRIDGE_SUPPORT = "frameworks/libs/native_bridge_support"
NATIVE_BRIDGE_PIN = {
    "url": "https://android.googlesource.com/platform/frameworks/libs/native_bridge_support",
    "commit": "3d6ed1bcc2f0be54f92cf40458253647e8891176",
}
PATCH_GROUPS = (("", "frameworks/libs/binary_translation"),
                ("native_bridge_support", NATIVE_BRIDGE_SUPPORT))


def read_sums(data):
    text = data.decode("ascii")
    if not text.endswith("\n") or "\r" in text:
        raise ValueError("SHA256SUMS must use LF and end with a newline")
    rows = {}
    for line in text[:-1].split("\n"):
        match = LINE.fullmatch(line)
        if not match or ".." in match[2].split("/") or match[2] in rows:
            raise ValueError(f"Invalid or duplicate SHA256SUMS line: {line!r}")
        rows[match[2]] = match[1]
    return rows


def sha256(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def check_bundle(bundle):
    """The build must contain exactly the files it lists."""
    got = read_sums((bundle / "SHA256SUMS").read_bytes())
    files = {p.relative_to(bundle).as_posix() for p in (bundle / "system").rglob("*") if not p.is_dir()}
    if files != set(got):
        raise ValueError(f"Files differ from SHA256SUMS: {sorted(files ^ set(got))}")
    for name, digest in got.items():
        path = bundle / name
        if path.is_symlink() or sha256(path) != digest:
            raise ValueError(f"{name} does not match its own SHA256SUMS")
    return sorted(got)


def compare(bundle, pinned):
    """The build must list exactly the pinned files."""
    built = (bundle / "SHA256SUMS").read_bytes()
    want, got = read_sums(pinned), read_sums(built)
    changed = sorted(n for n in want.keys() | got.keys() if want.get(n) != got.get(n))
    if changed or built != pinned:
        raise ValueError("The build differs from the pinned SHA256SUMS: " + (", ".join(changed) or "file order"))


def pack(bundle, names, target, version):
    """The same input always gives the same ZIP."""
    entries = [("SHA256SUMS", bundle / "SHA256SUMS"), ("NOTICE", ROOT / "NOTICE")]
    entries += [(name, bundle / name) for name in EXTRA] + [(name, bundle / name) for name in names]
    with zipfile.ZipFile(target, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for name, path in sorted(entries):
            info = zipfile.ZipInfo(name, (1980, 1, 1, 0, 0, 0))
            info.compress_type, info.create_system, info.external_attr = zipfile.ZIP_DEFLATED, 3, 0o100644 << 16
            data = path.read_bytes()
            if name == "MANIFEST.txt":
                # A repacked component can already carry these fields.
                data = re.sub(rb"(?m)^modavd-(?:version|patch-count):[^\n]*(?:\n|$)", b"", data)
                data = data.rstrip(b"\r\n") + (
                    f"\nmodavd-version:         {version}\n"
                    f"modavd-patch-count:     {len(patches())}\n"
                ).encode("ascii")
            archive.writestr(info, data)


def read_upstream(path=ROOT / "upstream.json"):
    data = json.loads(path.read_text(encoding="utf-8"))
    if set(data) != {"android", "packaging", "translator"} or data["android"] != "android17":
        raise ValueError("upstream.json: unexpected fields or Android version")
    for name in ("packaging", "translator"):
        item = data[name]
        if (set(item) != {"url", "commit"} or not COMMIT.fullmatch(item["commit"])
                or not item["url"].startswith("https://github.com/DigitalisX64/")):
            raise ValueError(f"upstream.json: {name} needs a Digitalis URL and a full commit")
    return data


def patches():
    """Validate independent contiguous numbering and return every patch in apply order."""
    directory = ROOT / "patches"
    names = []
    for group, _ in PATCH_GROUPS:
        source = directory / group
        if source.is_symlink():
            raise ValueError(f"Patch group must not be a symlink: {source}")
        for i, file in enumerate(sorted(source.glob("*.patch")), 1):
            if (not file.is_file() or file.is_symlink()
                    or not re.fullmatch(rf"{i:04d}-[a-z0-9-]+\.patch", file.name)):
                raise ValueError(f"patches/{group}: expected {i:04d}-<name>.patch, got {file.name}")
            names.append(file.relative_to(directory).as_posix())
    discovered = {p.relative_to(directory).as_posix() for p in directory.rglob("*.patch")}
    if discovered != set(names):
        raise ValueError(f"Patch outside a supported source group: {sorted(discovered - set(names))}")
    return names


def apply_patches(top):
    """Apply only the source groups verified by the pinned AOSP fetch receipt."""
    top = top.resolve(strict=True)
    sources = json.loads((top / ".digitalis-sources.json").read_text())
    upstream = read_upstream(ROOT / "upstream.json")
    if sources.get("android") != upstream["android"]:
        raise ValueError("AOSP patch target Android version does not match the pin")
    expected = {"frameworks/libs/binary_translation": upstream["translator"],
                NATIVE_BRIDGE_SUPPORT: NATIVE_BRIDGE_PIN}
    groups = dict(PATCH_GROUPS)
    targets = {}
    plan = []
    # Resolve and verify every target before applying any patch.
    for name in patches():
        group = name.rpartition("/")[0]
        target = groups[group]
        if target not in targets:
            actual = sources["projects"].get(target, {})
            if any(actual.get(key) != value for key, value in expected[target].items()):
                raise ValueError(f"Source pin mismatch for {target}")
            destination = (top / target).resolve(strict=True)
            if destination != top / target or not destination.is_dir():
                raise ValueError(f"Unexpected patch target path: {destination}")
            targets[target] = destination
        plan.append((ROOT / "patches" / name, targets[target]))
    if not plan:
        raise ValueError("No ModAVD patches")
    for file, destination in plan:
        print(f"== {file.relative_to(ROOT)} -> {destination.relative_to(top)}", flush=True)
        with file.open("rb") as source:
            subprocess.run(["patch", "--batch", "--forward", "--fuzz=0", "-p1",
                            "-d", str(destination)], stdin=source, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("env", help="print the pins for GITHUB_OUTPUT")
    apply = sub.add_parser("apply", help="apply both verified source patch series")
    apply.add_argument("top", type=Path)
    packing = sub.add_parser("pack", help="also packs a build that differs from the pinned hashes, as -unpinned")
    packing.add_argument("bundle", type=Path)
    packing.add_argument("out", type=Path)
    packing.add_argument("--output", type=Path, help="file for pinned=true or false, such as GITHUB_OUTPUT")
    comparing = sub.add_parser("compare", help="fail if the build differs from the pinned hashes")
    comparing.add_argument("bundle", type=Path)
    args = parser.parse_args()
    try:
        if args.command == "env":
            data = read_upstream()
            for name in ("packaging", "translator"):
                print(f"{name}_url={data[name]['url']}\n{name}={data[name]['commit']}")
            print(f"android={data['android']}")
            return
        if args.command == "apply":
            apply_patches(args.top)
            return
        pinned = (ROOT / "SHA256SUMS").read_bytes()
        if args.command == "compare":
            compare(args.bundle, pinned)
            return
        version = (ROOT / "VERSION").read_text(encoding="ascii").strip()
        names = check_bundle(args.bundle)
        is_pinned = (args.bundle / "SHA256SUMS").read_bytes() == pinned
        args.out.mkdir(parents=True, exist_ok=True)
        target = args.out / f"modavd-digitalis-{version}{'' if is_pinned else '-unpinned'}.zip"
        pack(args.bundle, names, target, version)
        if args.output:
            with args.output.open("a", encoding="ascii", newline="\n") as stream:
                stream.write(f"pinned={'true' if is_pinned else 'false'}\n")
        print(f"{target.name}: {len(names)} files, {sha256(target)}")
    except (ValueError, OSError, KeyError, TypeError, subprocess.CalledProcessError) as error:
        sys.exit(f"component: {error}")


if __name__ == "__main__":
    main()
