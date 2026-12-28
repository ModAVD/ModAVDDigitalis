#!/system/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Only invoked by hosted CI on a newly created, writable Google APIs AVD.
# No production device, explicit verity command, policy change or privilege plugin.
set -eu
[ "$(id -u)" = 0 ]
[ "$(getprop ro.build.version.sdk)" = 37 ]
[ "$(getprop ro.product.cpu.abi)" = x86_64 ]
[ "$(getprop ro.dalvik.vm.isa.arm64)" = x86_64 ]
[ "$(getprop ro.dalvik.vm.native.bridge)" = libndk_translation.so ]
[ "$(getenforce)" = Enforcing ]
[ "$(getprop ro.enable.native.bridge.exec)" = 1 ]
cd /data/local/tmp/digitalis-system-ci
sha256sum -c SHA256SUMS

# Locate the actual owning build property. Don't edit other partitions if the
# image's configuration changes; a different owner requires fixture review.
property=""
for candidate in /system/build.prop /system/etc/prop.default /vendor/build.prop \
    /system_ext/build.prop /product/build.prop /odm/etc/build.prop /default.prop; do
    if [ -f "$candidate" ] && grep -q '^ro\.dalvik\.vm\.native\.bridge=' "$candidate"; then
        resolved=$(readlink -f "$candidate")
        [ "$property" != "$resolved" ] || continue
        [ -z "$property" ] || { echo "Ambiguous native bridge property" >&2; exit 1; }
        property="$resolved"
    fi
done
case "$property" in /system/*) ;; *) echo "Unexpected property owner: $property" >&2; exit 1;; esac
grep -qx 'ro.dalvik.vm.native.bridge=libndk_translation.so' "$property"
[ "$(grep -c '^ro\.dalvik\.vm\.native\.bridge=' "$property")" = 1 ]

# Copy only verified component members, never overlay /system/bin wholesale.
# Replace a path atomically rather than following an existing symlink.
install_file() {
    src="$1"
    dest="$2"
    mode="$3"
    label="$4"
    [ -d "${dest%/*}" ]
    cp "$src" "$dest.digitalis-ci"
    chmod "$mode" "$dest.digitalis-ci"
    chown 0:0 "$dest.digitalis-ci"
    mv -f "$dest.digitalis-ci" "$dest"
    restorecon "$dest"
    if [ -n "$label" ]; then chcon "$label" "$dest"; fi
    ls -Z "$dest"
}
while read -r hash path; do
    case "$path" in
      system/lib64/*) mode=644; label=u:object_r:system_lib_file:s0 ;;
      system/bin/*) mode=755; label=u:object_r:system_file:s0 ;;
      system/etc/ld.config.arm64.txt) mode=644; label=u:object_r:system_linker_config_file:s0 ;;
      system/etc/*) mode=644; label="" ;;
      *) echo "Unexpected component path: $path" >&2; exit 1 ;;
    esac
    install_file "$path" "/$path" "$mode" "$label"
done < SHA256SUMS

# Stock init may register the original interpreter before berberis.rc.
# The same product runner also occupies that narrow compatibility path,
# as in the Manager's documented per-instance installation.
stock=/system/bin/ndk_translation_program_runner_binfmt_misc_arm64
test -x "$stock"
install_file system/bin/berberis_program_runner_binfmt_misc_arm64 "$stock" 755 u:object_r:system_file:s0
sed -i 's/^ro\.dalvik\.vm\.native\.bridge=libndk_translation\.so$/ro.dalvik.vm.native.bridge=libberberis_arm64.so/' "$property"
restorecon "$property"
grep -qx 'ro.dalvik.vm.native.bridge=libberberis_arm64.so' "$property"
(cd / && sha256sum -c /data/local/tmp/digitalis-system-ci/SHA256SUMS)

