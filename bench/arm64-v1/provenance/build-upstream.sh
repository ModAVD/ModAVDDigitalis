#!/usr/bin/env bash
# Build the exact Android 17 upstream pin without ModAVD's translator or native bridge changes.
# An optional second argument points to a clean v1.2.5 checkout to build the patched control instead.
set -euo pipefail
here=$(realpath "$(dirname "$0")")
work=$(realpath -m "${1:?supply a new output folder without spaces}")
[[ $work != *' '* ]] || { echo "Use a path without spaces" >&2; exit 2; }
pack=631dc9b3fae1a55bff2aa9f67bc546a09c3365fc
bt=293807044be2ea9d714d6dd3a14dde50cddaf584
expected=$here/upstream.sha256
release=${2:-}
if [[ -n $release ]]; then
    release=$(realpath "$release")
    test "$(git -C "$release" rev-parse HEAD)" = 18f25e80088a0b9392a8dfb7cd95da4a1089bf8e
    test -z "$(git -C "$release" status --porcelain)"
    expected=$here/rebuilt-v1.2.5.sha256
fi
mkdir "$work"
git init -q "$work/packaging"
git -C "$work/packaging" fetch -q --depth 1 https://github.com/DigitalisX64/digitalis_prebuilts "$pack"
git -C "$work/packaging" checkout -q --detach "$pack"
test "$(git -C "$work/packaging" rev-parse HEAD)" = "$pack"
tools=$work/packaging/scripts
aosp=$work/aosp
python3 "$tools/fetch_aosp_libs.py" --android android17 --work-dir "$work" \
    --framework-out "$work/framework-libs" --guest-out "$work/guest-libs"
python3 "$tools/fetch_source.py" --android android17 --top "$aosp" --jobs 4 --bt-ref "$bt"
python3 -B - "$here/SOURCES.json" "$aosp/.digitalis-sources.json" <<'PY'
import json, sys
from pathlib import Path
if json.loads(Path(sys.argv[1]).read_bytes()) != json.loads(Path(sys.argv[2]).read_bytes()):
    raise SystemExit("Upstream source set differs from the recorded input")
PY
if [[ -n $release ]]; then
    python3 -I -B "$release/scripts/component.py" apply "$aosp"
fi
bash "$tools/build.sh" "$aosp" "$work/framework-libs"
config="$aosp/frameworks/libs/binary_translation/berberis_config.mk"
python3 "$tools/package_bundle.py" package --config-mk "$config" \
    --product-out "$aosp/out/target/product/digitalis_prebuilts" --guest-libs "$work/guest-libs" \
    --out "$work/dist" --android android17 --date 2026-12-30 --username local \
    --sources "$aosp/.digitalis-sources.json" --license "$aosp/digitalis/LICENSE" --bt-ref "$bt"
python3 "$tools/verify_bundle.py" "$work"/dist/digitalis-prebuilts-*.tar.gz --config-mk "$config" --top "$aosp"
cd "$work/dist/digitalis-prebuilts"
cmp SHA256SUMS "$expected"
sha256sum --quiet -c SHA256SUMS
sha256sum SHA256SUMS
