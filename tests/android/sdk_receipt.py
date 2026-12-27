#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Record the installed Android SDK revisions, not a catalog advertisement."""
import argparse
import json
from pathlib import Path
import xml.etree.ElementTree as ET


def tag(node):
    return node.tag.rsplit("}", 1)[-1]


def package_version(path, package):
    root = ET.parse(path / "package.xml").getroot()
    local = [e for e in root.iter() if tag(e) == "localPackage" and e.get("path") == package]
    if len(local) != 1:
        raise ValueError(f"{package}: missing or ambiguous installed package.xml")
    rev, = [e for e in local[0] if tag(e) == "revision"]
    nums = {tag(e): e.text for e in rev}
    parts = [nums["major"]] + [nums[k] for k in ("minor", "micro") if k in nums]
    version = ".".join(parts)
    if "preview" in nums:
        version += f" rc{nums['preview']}"
    return version


def versions(lines, package):
    return sorted({cols[1].strip() for line in lines.splitlines()
                   if len(cols := line.split("|")) >= 3 and cols[0].strip() == package})


def installed(sdk, package, listing):
    path = sdk.joinpath(*package.split(";"))
    revision = package_version(path, package)
    reported = versions(listing, package)
    if reported != [revision]:
        raise ValueError(f"{package}: local package.xml {revision!r}, installed listing {reported!r}")
    props = dict(line.split("=", 1) for line in (path / "source.properties").read_text().splitlines()
                 if "=" in line)
    return revision, props.get("Pkg.Revision", "").strip()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk", type=Path, required=True)
    parser.add_argument("--image", required=True)
    parser.add_argument("--installed", type=Path, required=True)
    parser.add_argument("--catalog", type=Path, required=True)
    args = parser.parse_args()
    listing = args.installed.read_text()
    image_rev, image_prop = installed(args.sdk, args.image, listing)
    emu_rev, emu_prop = installed(args.sdk, "emulator", listing)
    catalog = args.catalog.read_text().split("Available Packages:", 1)[-1]
    print(json.dumps({"image": args.image, "image_revision": image_rev,
                      "emulator_revision": emu_rev, "package_xml_verified_by_installed_list": True,
                      "catalog_image_revisions": versions(catalog, args.image),
                      "image_source_properties": image_prop,
                      "emulator_source_properties": emu_prop}))


if __name__ == "__main__":
    main()

