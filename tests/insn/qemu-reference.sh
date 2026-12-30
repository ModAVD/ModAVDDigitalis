#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# CI-only independent oracle. Do not install a foreign Debian package into
# the hosted OS or register any binfmt handler. Extract only its static tool.
set -euo pipefail
out="$1"
mkdir -p "$out"
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
pkg='qemu-user_11.1.4+ds-1_amd64.deb'
sha='090447abceee6930b8ecafd9abba24ac7ed41ffcde13570935e6cb08371a1747'
# Give up on a server that does not answer or all but stops sending, not on a slow one.
fetch() {
  curl --fail --silent --show-error --location --proto '=https' --proto-redir '=https' --retry 2 \
    --connect-timeout 20 --speed-limit 1000 --speed-time 60 "$@"
}
if ! fetch "https://deb.debian.org/debian/pool/main/q/qemu/$pkg" -o "$tmp/oracle.deb"; then
  # Debian mirrors expire old versions. Snapshot's per-architecture file ID
  # is only a locator; the same pinned SHA-256 below authenticates both paths.
  fetch 'https://snapshot.debian.org/mr/binary/qemu-user/1%3A11.1.4%2Bds-1/binfiles' -o "$tmp/meta"
  blob=$(jq -er '[.result[] | select(.architecture == "amd64") | .hash] | unique | if length == 1 then .[0] else error("ambiguous architecture") end' "$tmp/meta")
  [[ "$blob" =~ ^[0-9a-f]{40}$ ]]
  fetch "https://snapshot.debian.org/file/$blob" -o "$tmp/oracle.deb"
fi
(cd "$tmp" && printf '%s  %s\n' "$sha" oracle.deb | sha256sum --strict -c -)
dpkg-deb --fsys-tarfile "$tmp/oracle.deb" | tar -xf - -C "$tmp" ./usr/bin/qemu-aarch64
install -m 0755 "$tmp/usr/bin/qemu-aarch64" "$out/qemu-aarch64"
"$out/qemu-aarch64" --version | tee "$out/VERSION"
grep -Eq '^qemu-aarch64 version 11\.1\.4([ (]|$)' "$out/VERSION"
(cd "$out" && sha256sum qemu-aarch64 > SHA256SUMS)
