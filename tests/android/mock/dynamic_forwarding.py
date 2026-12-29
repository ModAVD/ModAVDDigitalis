#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""CI-only actual ordinary graphics proc-address fixtures and exact receipts.

Use the actual prepared source and generated Vulkan table, no real graphics
service. Valid public ABI objects and local fake host functions only.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess as sp
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
sys.path.insert(0, str(HERE))
from coverage import TABLE, array, cpp_text, extra_tables
from custom_forwarding import one, insert

WORDS = 257
# DynamicFrame supplies six fixed invocation words before the value payload:
# inspected, registered, exact enum value, host-wrapped, code slot, code.
ENTRY_WORDS = 6
EGL = {
    "forward:libEGL:eglGetProcAddress": "outer",
    **{f"proc:egl:{s}": s for s in (
        "glGetError", "glBindTexture", "glClearColor", "glGetIntegerv", "glRequestExtensionANGLE")},
}
VULKAN = {
    "forward:libvulkan:vkGetDeviceProcAddr": "outer_device",
    "forward:libvulkan:vkGetInstanceProcAddr": "outer_instance",
    **{f"proc:vulkan:{s}": s for s in (
        "vkDeviceWaitIdle", "vkEnumerateInstanceVersion", "vkCmdDraw", "vkWaitForFences",
        "vkResetFences", "vkCmdBindDescriptorSets", "vkQueueSubmit", "vkQueueSubmit2",
        "vkQueueSubmit2KHR", "vkCmdPipelineBarrier", "vkCmdPipelineBarrier2",
        "vkCmdPipelineBarrier2KHR", "vkUpdateDescriptorSets")},
}
FILES = ("digitalis_ci_dynamic_common.h", "digitalis_ci_dynamic_egl_test.cc",
         "digitalis_ci_dynamic_vulkan_test.cc")
VULKAN_GEN = "libberberis_android_api_libvulkan_vulkan_xml_headers_arm64_to_x86_64"


def cases():
    return {key: {"suite": suite, "test": test, "vectors": 2, "words": WORDS}
            for suite, group in (("DISABLED_DigitalisDynamicEgl", EGL),
                                 ("DISABLED_DigitalisDynamicVk", VULKAN))
            for key, test in group.items()}


def selected():
    return set(cases())


def source_prefix(text, namespace_end):
    # Both original ordinary source files place the device library's actual
    # export-table inclusion and InitProxyLibrary after this architecture
    # selection. Keep the original functions above it, without linking the
    # device's external driver functions or registering a shipping library.
    anchor = "#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM) && defined(__i386__)"
    if text.count(anchor) != 1 or text.count('extern "C" void InitProxyLibrary(') != 1:
        raise ValueError("Unexpected ordinary graphics source layout")
    body = text.split(anchor, 1)[0].rstrip()
    if 'InitProxyLibrary(' in body:
        raise ValueError("Ordinary graphics fixture unexpectedly includes shipping init")
    return body + "\n" + namespace_end + "\n"


def verify_sources(api, bt):
    _, overrides = extra_tables(bt)
    for lib, keys in (("libEGL", ("eglGetProcAddress",)),
                      ("libvulkan", ("vkGetDeviceProcAddr", "vkGetInstanceProcAddr"))):
        table = array(cpp_text(api / lib / TABLE), "KnownTrampoline", "kKnownTrampolines")
        for symbol in keys:
            one(rf'\{{\s*"{symbol}"\s*,\s*DoCustomTrampolineWithThunk_{symbol}\s*,[^}}]+\}}',
                table, symbol + " primary registration")
            if (symbol in overrides.get(lib, set())) != (lib == "libEGL"):
                raise ValueError(f"Unexpected ordinary proc override: {lib}:{symbol}")
    egl_table = (api / "libEGL/proxy/opengl_trampolines-inl.h").read_text()
    extra = bt / "android_api/digitalis_extra_proxy/digitalis_extra_libegl_trampolines.cc"
    angle_table = array(cpp_text(extra), "AngleProc", "kAngleProcs")
    core_signatures = {
        "glGetError": "uint32_t(void)",
        "glBindTexture": "void(uint32_t, uint32_t)",
        "glClearColor": "void(float, float, float, float)",
        "glGetIntegerv": "void(uint32_t, void*)",
    }
    for key in EGL:
        if not key.startswith("proc:"):
            continue
        name = key.split(":")[-1]
        if name == "glRequestExtensionANGLE":
            one(rf'\{{\s*"{name}"\s*,\s*WrapAs<void \(\*\)\(const char\*\)>',
                angle_table, name + " actual ANGLE registration")
            if f'"{name}"' in egl_table:
                raise ValueError("ANGLE case no longer demonstrates the actual extra registration")
        else:
            signature = re.escape(core_signatures[name])
            one(rf'\{{\s*"{name}"\s*,\s*GetTrampolineFunc<{signature}>\(\)',
                egl_table, name + " ordinary EGL registration")
    one(r'\{\s*"eglGetProcAddress"\s*,\s*DoDigitalisEglGetProcAddress\s*,\s*nullptr\s*\}',
        array(cpp_text(extra), "KnownTrampoline", "kDigitalisLibEGLOverrides"), "ordinary EGL chain")
    return extra.read_text()


def add_test_sources(text):
    marker = '    name: "libberberis_digitalis_extra_proxy_arm64_unit_tests",'
    if text.count(marker) != 1:
        raise ValueError("Ordinary graphics host test module changed")
    before, tail = text.split(marker)
    body, end, rest = tail.partition("\n}\n")
    if not end:
        raise ValueError("Malformed ordinary graphics host test module")
    body = insert(body, '        "digitalis_ci_custom_window_test.cc",',
                  '        "digitalis_ci_custom_window_test.cc",\n'
                  '        "digitalis_ci_dynamic_egl_test.cc",\n'
                  '        "digitalis_ci_dynamic_vulkan_test.cc",')
    header_anchor = '        "berberis_test_utils_headers",'
    extra_headers = ("hwvulkan_headers", "vulkan_headers", "libberberis_guest_loader_headers",
                     "libberberis_guest_os_primitives_headers")
    body = insert(body, header_anchor, header_anchor + "\n" +
                  "\n".join(f'        "{h}",' for h in extra_headers))
    if any(field in body for field in ("generated_headers:", "include_dirs:", "cflags:")):
        raise ValueError("Unexpected host module flags; review ordinary graphics fixture wiring")
    body += (
        '\n    generated_headers: ["' + VULKAN_GEN + '"],\n'
        '    include_dirs: [\n'
        '        "frameworks/libs/native_bridge_support/android_api/libvulkan/proxy",\n'
        '        "frameworks/libs/native_bridge_support/android_api/libEGL/proxy",\n'
        '        "frameworks/libs/native_bridge_support/android_api/libEGL/proxy/include",\n'
        '        "frameworks/native/opengl/include",\n'
        '    ],\n'
        '    cflags: ["-DVK_USE_PLATFORM_ANDROID_KHR"],'
    )
    return before + marker + body + end + rest


def prepare(top, out):
    bt = top / "frameworks/libs/binary_translation"
    api = top / "frameworks/libs/native_bridge_support/android_api"
    extra = verify_sources(api, bt)
    registration = 'REGISTER_DIGITALIS_EXTRA_TRAMPOLINE_OVERRIDES("libEGL.so", kDigitalisLibEGLOverrides)'
    # Keep the actual chain/table implementation; reference the row directly
    # from the ordinary fixture, rather than installing its library globally.
    extra = insert(extra, registration, "// The host fixture calls the actual row locally.")
    egl = source_prefix((api / "libEGL/proxy/egl_trampolines.cc").read_text(),
                        "}  // namespace\n}  // namespace berberis")
    # The guest-to-host EGL helper is retained for fidelity but its only caller
    # follows the omitted export-table block; avoid -Wunused-function in this TU.
    egl = insert(egl, "HostCode WrapEglGuestFunction(",
                 "[[maybe_unused]] HostCode WrapEglGuestFunction(")
    vulkan = source_prefix((api / "libvulkan/proxy/vulkan_trampolines.cc").read_text(),
                           "}  // namespace berberis")
    # The pinned ARM64 converter can discard command-buffer tracking at
    # compile time. Keep the actual source and annotate only its unused mutex.
    mutex_decl = "std::mutex g_primary_command_buffer_mutex;"
    vulkan = insert(vulkan, mutex_decl, "[[maybe_unused]] " + mutex_decl)
    egl_fixture = insert((HERE / "dynamic_egl_test.cc").read_text(), "// @UPSTREAM_EGL@", egl)
    egl_fixture = insert(egl_fixture, "// @EXTRA_EGL@", extra)
    vk_fixture = insert((HERE / "dynamic_vulkan_test.cc").read_text(), "// @UPSTREAM_VULKAN@", vulkan)
    files = dict(zip(FILES, ((HERE / "dynamic_common.h").read_text(), egl_fixture, vk_fixture)))
    dst = bt / "android_api/digitalis_extra_proxy"
    hashes = {}
    for name, source in files.items():
        (dst / name).write_text(source)
        hashes[name] = hashlib.sha256(source.encode()).hexdigest()
    bp = dst / "Android.bp"
    bp.write_text(add_test_sources(bp.read_text()))
    out.write_text(json.dumps({"cases": cases(), "fixture_sha256": hashes}, indent=2) + "\n")
    print(f"Ordinary graphics procedure fixtures: {len(cases())} keys, {2*len(cases())} vectors")


def read_manifest(path):
    plan = json.loads(path.read_text())
    hashes = plan["fixture_sha256"]
    if (plan["cases"] != cases() or set(hashes) != set(FILES)
            or any(not re.fullmatch(r"[a-f0-9]{64}", digest) for digest in hashes.values())):
        raise ValueError("Compiled ordinary graphics fixtures differ from selected cases")
    return plan


def parse_case(raw, key):
    spec = cases()[key]
    found = {}
    for line in raw.splitlines():
        if not line.startswith("C_DYNAMIC\t"):
            continue
        cols = line.split("\t")
        if (len(cols) != 5 or cols[1] != key or cols[2] not in {"0", "1"}
                or cols[2] in found
                or any(not re.fullmatch(r"(?:[0-9a-f]+,)+", c) for c in cols[3:])):
            raise ValueError(f"Malformed ordinary graphics receipt: {key}")
        values = [[int(x, 16) for x in c.rstrip(",").split(",")] for c in cols[3:]]
        for vector in values:
            if (len(vector) != WORDS or not ENTRY_WORDS < vector[0] < WORDS
                    or any(vector[1 + vector[0]:])):
                raise ValueError(f"Incomplete or ambiguous graphics values: {key}")
        expected = values[0]
        if expected[1:3] != [1, 1] or not 0 <= expected[3] <= 0xff or expected[4:7] != [1, 1, 1]:
            raise ValueError(f"Missing strict host-wrapper expectation: {key}")
        found[cols[2]] = values
    if set(found) != {"0", "1"}:
        raise ValueError(f"Missing ordinary graphics vectors: {key}")
    passage = f"{spec['suite']}.{spec['test']}"
    if not re.search(r"^\[\s*OK\s*\] " + re.escape(passage) + r" \(", raw, re.M):
        raise ValueError(f"Actual ordinary graphics GTest passage absent: {key}")
    return [found[i][0] for i in ("0", "1")], [found[i][1] for i in ("0", "1")]


def run(root, manifest, out):
    plan = read_manifest(manifest)
    out.mkdir(parents=True, exist_ok=True)
    (out / "manifest.json").write_text(json.dumps(plan, indent=2) + "\n")
    binary = root / "bin/berberis_arm64_host_tests"
    env = dict(os.environ, LD_LIBRARY_PATH=str(root / "lib64"))
    statuses = {}
    for key, spec in cases().items():
        name = f"{spec['suite']}.{spec['test']}"
        log = out / (name + ".txt")
        try:
            proc = sp.run([str(binary), "--gtest_color=no", "--gtest_also_run_disabled_tests",
                           f"--gtest_filter={name}"], cwd=binary.parent, env=env,
                          text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT, timeout=30)
            log.write_text(proc.stdout)
            exp, actual = parse_case(proc.stdout, key)
            if proc.returncode != 0 or exp != actual:
                raise ValueError(f"ordinary graphics value mismatch or exit {proc.returncode}")
            statuses[key] = "observed"
        except (ValueError, OSError, sp.SubprocessError) as error:
            if not log.is_file():
                prefix = getattr(error, "output", None) or ""
                if isinstance(prefix, bytes):
                    prefix = prefix.decode(errors="replace")
                log.write_text(prefix + "\n" + str(error))
            statuses[key] = "error"
            for line in log.read_text().splitlines():
                if line.startswith("C_DYNAMIC_ENTRY\t"):
                    print(line, file=sys.stderr)
            print(f"{key}: {error}", file=sys.stderr)
    (out / "statuses.json").write_text(json.dumps(statuses, indent=2) + "\n")
    print(f"Ordinary graphics procedures: {sum(v == 'observed' for v in statuses.values())}/{len(cases())}")
    return any(s != "observed" for s in statuses.values())


def receipts(directory):
    read_manifest(directory / "manifest.json")
    states = json.loads((directory / "statuses.json").read_text())
    if set(states) != selected() or any(v not in {"observed", "error"} for v in states.values()):
        raise ValueError("Missing or unknown ordinary graphics status")
    results = []
    for key, spec in cases().items():
        try:
            name = f"{spec['suite']}.{spec['test']}"
            expected, actual = parse_case((directory / (name + ".txt")).read_text(), key)
            results.append(dict(entry=key, status=states[key], expected=expected, actual=actual))
        except (ValueError, OSError) as exc:
            results.append(dict(entry=key, status="error", expected=None, actual=None,
                                diagnostic=str(exc)))
    return results


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="action", required=True)
    prep = sub.add_parser("prepare")
    prep.add_argument("top", type=Path)
    prep.add_argument("manifest", type=Path)
    execute = sub.add_parser("run")
    execute.add_argument("root", type=Path)
    execute.add_argument("manifest", type=Path)
    execute.add_argument("out", type=Path)
    args = parser.parse_args()
    if args.action == "prepare":
        prepare(args.top, args.manifest)
    else:
        raise SystemExit(run(args.root.resolve(), args.manifest, args.out))
