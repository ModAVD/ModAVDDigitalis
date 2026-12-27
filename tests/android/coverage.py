#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Derive the denominator from the patched sources used in this build."""
import argparse
import json
from pathlib import Path
import re
import subprocess
import sys

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
TABLE = "proxy/trampolines_arm64_to_x86_64-inl.h"


def names(lines, source):
    rows = [s for s in lines.splitlines() if s and not s.startswith("#")]
    if len(set(rows)) != len(rows):
        raise ValueError(f"{source}: duplicate item")
    return set(rows)


def inventory(root):
    result = names((HERE / "device-scenarios.txt").read_text(), "device scenarios")
    libs = {line.split("libberberis_proxy_", 1)[1][:-3] for line in
            (REPO / "SHA256SUMS").read_text().splitlines() if "lib64/libberberis_proxy_" in line}
    if not libs:
        raise ValueError("No proxy libraries in the component")
    for lib in sorted(libs):
        table = (root / lib / TABLE).read_text()
        entries = re.findall(r'^\s*\{\s*"([^"]+)"\s*,\s*([^,]+)', table, re.MULTILINE)
        if not entries:
            raise ValueError(f"No ARM64 trampoline rows for {lib}")
        for sym, trampoline in entries:
            if trampoline.strip() != "DoBadTrampoline":
                result.add(f"forward:{lib}:{sym}")
        symbols = json.loads((root / lib / "proxy/api_arm64.json").read_text())["symbols"]
        if not symbols:
            raise ValueError(f"No ARM64 ABI entries for {lib}")
        result.update(f"resolve:{lib}:{s}" for s in symbols)
    # Resolve still includes the advertised ABI symbols; these additional keys
    # cover function-pointer dispatch (including entries never exported by a DSO).
    egl = (root / "libEGL/proxy/opengl_trampolines-inl.h").read_text()
    egl_rows = {sym for sym, thunk in re.findall(
        r'^\s*\{\s*"([^"]+)"\s*,\s*([^,]+)', egl, re.MULTILINE) if thunk.strip() != "nullptr"}
    if not egl_rows:
        raise ValueError("No callable EGL dynamic entry points")
    result.update(f"proc:egl:{s}" for s in egl_rows)
    soong = root.parents[3] / "out/soong/.intermediates/frameworks/libs/binary_translation/android_api/libvulkan"
    genrule = soong / "libberberis_android_api_libvulkan_vulkan_xml_headers_arm64_to_x86_64"
    headers = sorted(genrule.rglob("vulkan_xml-inl.h"))
    if not headers:
        raise ValueError(f"No ARM64 Vulkan forwarding header under {genrule}")
    per_header = []
    for header in headers:
        text = header.read_text()
        body = text.split("GetMapForvkGetProcAddr() {", 1)[1].split("static_assert(IsSorted", 1)[0]
        per_header.append(set(re.findall(r'\{\s*"(vk\w+)"\s*,', body)))
    if not per_header[0] or any(s != per_header[0] for s in per_header):
        raise ValueError("Empty or conflicting ARM64 Vulkan procedure maps")
    result.update(f"proc:vulkan:{s}" for s in per_header[0])
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--api", type=Path, help="Patched native_bridge_support/android_api")
    parser.add_argument("--write-inventory", type=Path)
    parser.add_argument("--inventory", type=Path)
    parser.add_argument("--receipt", type=Path)
    parser.add_argument("--table", type=Path)
    parser.add_argument("--base")
    args = parser.parse_args()
    if args.api:
        required = inventory(args.api)
        args.write_inventory.write_text("\n".join(sorted(required)) + "\n")
        print(f"{len(required)} named Android checks from the build's source")
        return
    if not args.inventory.is_file():
        print("Missing Android inventory from component job")
        raise SystemExit(1)
    if args.receipt.is_file():
        receipt = json.loads(args.receipt.read_text())
    else:
        print("No guest receipt: the emulator or shared setup did not complete.")
        receipt = {}
    required = names(args.inventory.read_text(), "build inventory")
    done = set(receipt.get("checked", []))
    rows = receipt.get("vectors", [])
    for i in range(5):
        row = next((v for v in rows if v["case"] == i), None)
        if not row:
            print(f"- ARM64 vector {i}: not reached")
        else:
            print(f"- ARM64 vector {i} ({row['a']},{row['b']}): {row['status']}; "
                  f"expected={row.get('expected', 'see diagnostic')}; "
                  f"actual={row.get('actual', 'not recorded')} {row.get('diagnostic','')}")

    pending_path = HERE / "not-yet-tested.txt"
    pending = names(pending_path.read_text(), "pending")
    omitted = required - pending - done
    stale = (pending & done) | ((done | pending) - required)
    growth = set()
    if args.base and re.fullmatch(r"[a-f0-9]{40}", args.base) and args.base != "0"*40:
        path = pending_path.relative_to(REPO).as_posix()
        old = subprocess.run(["git", "ls-tree", "--name-only", args.base, "--", path],
                             cwd=REPO, check=True, text=True, capture_output=True)
        if old.stdout.strip():
            data = subprocess.check_output(["git", "show", f"{args.base}:{path}"], cwd=REPO, text=True)
            growth = pending - names(data, "base pending")
    if args.table:
        args.table.write_text("item\tstatus\n" + "".join(
            f"{item}\t{('value-checked' if item in done else 'pending' if item in pending else 'missing/failed')}\n"
            for item in sorted(required)))

    print(f"required={len(required)} value-checked={len(done)} explicitly pending={len(pending)}")
    for title, diff in (("Unaccounted", omitted), ("Stale/unknown", stale), ("Grew", growth)):
        for item in sorted(diff):
            print(f"{title}: {item}", file=sys.stderr)
    if omitted or stale or growth:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
