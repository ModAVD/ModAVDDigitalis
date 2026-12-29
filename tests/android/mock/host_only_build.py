#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Derive the Android host-only build entry point from the pinned CI tool.

Use the same reduced tree, headers, environment, lunch and missing-inputs
validation as the shipping build. Change only the target list and explicitly
request unlimited Ninja keep-going in this hosted job's private script copy.
The original shipping script and final nonzero status are preserved.
"""
import argparse
from pathlib import Path

TARGET_BLOCK = '''targets_file="$top/.digitalis-targets"
python3 "$script_dir/package_bundle.py" targets \\
  --config-mk frameworks/libs/binary_translation/berberis_config.mk \\
  --product-out "out/target/product/$product" > "$targets_file"

mapfile -t build_targets < "$targets_file"
host_test_targets=(
  berberis_arm64_host_tests
  berberis_native_bridge_load_error_tests
)'''
HOST_ONLY = '''# Test-only host executable; no distribution or shipping targets.
build_targets=()
host_test_targets=(
  berberis_arm64_host_tests
)'''
# All three invocations use precisely these arrays in the pinned script.
# Pinned Soong already interprets bare -k as zero; spell the limit out in
# the host-only copy and preserve the original status assignment.
ORIGINAL_COMPILE = 'm -k -j"$(nproc)" "${build_targets[@]}" "${host_test_targets[@]}" || status=$?'
HOST_COMPILE = 'm -k0 -j"$(nproc)" "${build_targets[@]}" "${host_test_targets[@]}" || status=$?'
STATUS_EXIT = 'exit "$status"'
EXPECTED_INVOCATIONS = (
    'm --skip-ninja "${build_targets[@]}" "${host_test_targets[@]}"',
    '    "${build_targets[@]}" "${host_test_targets[@]}" \\',
    ORIGINAL_COMPILE,
)


def host_only_source(source):
    if source.count(TARGET_BLOCK) != 1:
        raise ValueError("Pinned packaging target definition changed; review the split build")
    for line in EXPECTED_INVOCATIONS:
        if source.count(line) != 1:
            raise ValueError("Pinned packaging build invocation changed; review the split build")
    if source.count(STATUS_EXIT) != 1:
        raise ValueError("Pinned packaging failure exit changed; review the split build")
    return source.replace(TARGET_BLOCK, HOST_ONLY).replace(ORIGINAL_COMPILE, HOST_COMPILE)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    # The pinned script derives script_dir/repo_root from its own location.
    if args.source.resolve() == args.output.resolve() or args.source.parent.resolve() != args.output.parent.resolve():
        raise ValueError("Use a new sibling script in the private CI packaging checkout")
    args.output.write_text(host_only_source(args.source.read_text()))
    print("Android forwarding host-only target: berberis_arm64_host_tests (Soong -k0; failure status retained)")


if __name__ == "__main__":
    main()
