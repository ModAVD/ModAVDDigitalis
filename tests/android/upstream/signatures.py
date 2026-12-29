#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare the signatures in the forwarding tables with the functions that the NDK headers declare.

The forwarding mocks take their expected values from the same tables, so they cannot notice a signature
that is wrong there. The NDK compiler can: it only checks, nothing is linked or run. One line per function;
the compiler's own message for that line says whether the two agree. A function that the headers do not
declare, or declare in a way that cannot be compared (overloaded, variadic, a structure passed by value),
is compared with the platform's api_arm64.json instead. The tables were generated from that file,
so this second comparison finds an edited line but not a mistake in the source: it is not independent.

What counts is what decides registers: pointer, float, and integer width and signedness. Of an enum only the
width counts: the platform data that the tables come from calls every enum unsigned, also one with negative values.
"""
import argparse
import collections
import json
from pathlib import Path
import re
import subprocess as sp
import sys

REPO = Path(__file__).resolve().parents[3]
API = REPO / "src/native_bridge_support/android_api"
TABLE = "proxy/trampolines_arm64_to_x86_64-inl.h"
ANDROID = ("jni.h", "android/*.h")
GLES = ("GLES3/gl32.h", "GLES2/gl2ext.h")
# Library: headers in the NDK, macros that make them declare functions.
LIBS = {
    "libc": (("dirent.h", "fcntl.h", "malloc.h", "netdb.h", "pthread.h", "resolv.h", "semaphore.h", "setjmp.h", "signal.h",
              "stdio.h", "stdlib.h", "string.h", "sys/system_properties.h", "time.h", "unistd.h"), ()),
    "libm": (("math.h", "fenv.h"), ()),
    "libandroid": (ANDROID, ()), "libbinder_ndk": (ANDROID, ()), "libjnigraphics": (ANDROID, ()),
    "libnativehelper": (ANDROID, ()), "libnativewindow": (ANDROID, ()), "libneuralnetworks": (ANDROID, ()),
    "libaaudio": (("aaudio/*.h",), ()), "libamidi": (("amidi/*.h",), ()), "libcamera2ndk": (("camera/*.h",), ()),
    "libmediandk": (("media/*.h",), ()), "libOpenSLES": (("SLES/*.h",), ()), "libOpenMAXAL": (("OMXAL/*.h",), ()),
    "libEGL": (("EGL/egl.h", "EGL/eglext.h"), ("EGL_EGLEXT_PROTOTYPES",)),
    "libGLESv1_CM": (("GLES/gl.h", "GLES/glext.h"), ("GL_GLEXT_PROTOTYPES",)),
    "libGLESv2": (GLES, ("GL_GLEXT_PROTOTYPES",)), "libGLESv3": (GLES, ("GL_GLEXT_PROTOTYPES",)),
    "libvulkan": (("vulkan/vulkan.h",), ("VK_USE_PLATFORM_ANDROID_KHR",)),
}
# Rows known to differ from the NDK header: library and function, then the exact signature in the table and why.
# Known errors, not exceptions: a row that is gone, changed or right again fails until it is removed here.
KNOWN = {
    ("libc", "memcmp"): ("auto(void*, void*, int32_t) -> int32_t",
                         "The length is a size_t. Without effect so far: ProxyLibraryBuilder gives memcmp a call of its own, "
                         "Arm64LibcMemcmp or a direct one, and does not use this signature."),
}
PRELUDE = """
#include <cstddef>
#include <cstdint>
#include <type_traits>
namespace signature_check {
constexpr int kSame = 0, kDiffers = 1, kOther = 2;
template <typename T>
constexpr int Class() {
  using U = std::remove_cv_t<T>;
  if constexpr (std::is_void_v<U>) return 1;
  else if constexpr (std::is_pointer_v<U> || std::is_reference_v<U>) return 2;
  else if constexpr (std::is_enum_v<U>) return 400 + sizeof(U);
  else if constexpr (std::is_same_v<U, char>) return 3;
  else if constexpr (std::is_floating_point_v<U>) return 100 + sizeof(U);
  else if constexpr (std::is_integral_v<U>) return (std::is_signed_v<U> ? 200 : 300) + sizeof(U);
  else return 0;
}
// Plain char is signed on one side of the bridge and unsigned on the other. An enum is an integer of its width.
constexpr bool Equal(int header, int table) {
  return header == table || (header == 3 && table % 100 == 1 && table > 200) ||
         (header > 400 && (table == header - 200 || table == header - 100));
}
template <typename Declared, typename Table>
struct Comparison { static constexpr int Get() { return kOther; } };
template <typename R, typename... A, typename Q, typename... B>
struct Comparison<R (*)(A...), Q(B...)> {
  static constexpr int Get() {
    if constexpr (sizeof...(A) != sizeof...(B)) {
      return kDiffers;
    } else {
      if (Class<R>() == 0 || ((Class<A>() == 0) || ...)) return kOther;
      return Equal(Class<R>(), Class<Q>()) && (Equal(Class<A>(), Class<B>()) && ...) ? kSame : kDiffers;
    }
  }
};
template <typename R, typename... A, typename Table>
struct Comparison<R (*)(A...) noexcept, Table> : Comparison<R (*)(A...), Table> {};
}  // namespace signature_check
extern "C" int signature_check_control(void*, int, float);
enum signature_check_enum { signature_check_negative = -1 };
extern "C" signature_check_enum signature_check_enum_control(signature_check_enum);
"""
# (function above, signature, whether they agree). In every file, so that a header that stops the compiler
# early cannot make the remaining lines look right.
CONTROLS = (*(("signature_check_control", signature, agrees) for signature, agrees in (
                ("auto(void*, int32_t, float) -> int32_t", True), ("auto(void*, int64_t, float) -> int32_t", False),
                ("auto(void*, int32_t) -> int32_t", False), ("auto(int64_t, int32_t, float) -> int32_t", False),
                ("auto(void*, int32_t, int32_t) -> int32_t", False), ("auto(void*, int32_t, float) -> uint32_t", False),
                ("auto(void*, int32_t, float) -> void", False))),
            *(("signature_check_enum_control", signature, agrees) for signature, agrees in (
                ("auto(uint32_t) -> uint32_t", True), ("auto(int32_t) -> int32_t", True),
                ("auto(uint64_t) -> uint32_t", False), ("auto(float) -> uint32_t", False))))


def table_rows(text):
    """symbol -> signature, for every row that uses the ordinary generated trampoline."""
    rows = {}
    for symbol, expression in re.findall(r'^\s*\{"([^"]+)",\s*(.*?),\s*reinterpret_cast<void\*>\(\w+\)\s*\},', text, re.M):
        match = re.fullmatch(r"GetTrampolineFunc<(auto\(.*)>\(\)", expression)
        if match:
            if symbol in rows:
                raise ValueError(f"Duplicate row {symbol}")
            rows[symbol] = match[1]
    return rows


def line(name, signature):
    comparison = f"signature_check::Comparison<decltype(&::{name}), {signature}>::Get()"
    return (f'static_assert({comparison} != signature_check::kOther, "OTHER"); '
            f'static_assert({comparison} != signature_check::kDiffers, "DIFFERS");\n')


def source(headers, defines, rows):
    """The file to check, and which of its lines belongs to which function (or control number)."""
    text = "".join(f"#define {name} 1\n" for name in defines)
    text += "".join(f"#include <{name}>\n" for name in headers) + PRELUDE
    owners = {}
    for owner, name, signature in [*((i, name, s) for i, (name, s, _) in enumerate(CONTROLS)),
                                   *((symbol, symbol, s) for symbol, s in rows.items())]:
        owners[text.count("\n") + 1] = owner
        text += line(name, signature)
    return text, owners


def verdicts(diagnostics, filename, owners):
    """same / differs / not declared / cannot compare, from the compiler's messages about each line."""
    result = dict.fromkeys(owners.values(), "same")
    if re.search(r": fatal error: ", diagnostics):
        raise ValueError("The compiler stopped early: " + re.search(r"^.*: fatal error: .*$", diagnostics, re.M)[0])
    for path, number, message in re.findall(r"^(.+?):(\d+):\d+: error: (.*)$", diagnostics, re.M):
        owner = owners.get(int(number)) if Path(path).name == filename else None
        if owner is None:
            continue  # In a header. The declarations after it are still read.
        # Whatever else the compiler says about a line, a function that does not exist was not compared.
        if message.startswith("no member named "):
            result[owner] = "not declared"
        elif result[owner] != "not declared":
            if re.search(r'^static.assert.*\bDIFFERS"?$', message):
                result[owner] = "differs"
            elif result[owner] != "differs":
                result[owner] = "cannot compare"
    for index, (name, signature, agrees) in enumerate(CONTROLS):
        if result.pop(index) != ("same" if agrees else "differs"):
            raise ValueError(f"The comparison does not work here: {name} {signature}")
    return result


def classes(signature):
    """Argument and result classes of a table signature, as platform_verdict() names them."""
    depth, end = 0, 0
    for end, char in enumerate(signature):
        depth += (char == "(") - (char == ")")
        if char == ")" and not depth:
            break
    arguments, item, depth = [], "", 0
    for char in signature[5:end] + ",":
        depth += (char == "(") - (char == ")")
        if char == "," and not depth:
            arguments.append(item.strip())
            item = ""
        else:
            item += char
    result = signature[end + 1:].strip().removeprefix("->").strip()
    def one(name):
        if "(" in name or name.endswith("*"):
            return "pointer"
        return {"float": "float32", "double": "float64", "size_t": "uint64", "bool": "uint8"}.get(name, name.removesuffix("_t"))
    return [] if arguments == ["void"] else [one(name) for name in arguments], one(result)


def platform_verdict(api, symbol, signature):
    types = api["types"]
    def one(name):
        if name == "void":
            return name
        kind = types.get(name, {}).get("kind")
        if kind == "const":
            return one(types[name].get("base_type", ""))
        if kind in {"pointer", "reference"}:
            return "pointer"
        # The names say the rest, for example "unsigned int32", "char8" or "float64".
        match = re.fullmatch(r"(unsigned |signed )?(int|char|float)(\d+)", name)
        if name == "bool":
            return "uint8"
        if kind not in {"int", "char", "float"} or not match:
            return None
        return ("char8" if name == "char8" else
                ("float" if match[2] == "float" else "uint" if match[1] == "unsigned " else "int") + match[3])
    function = types.get(api["symbols"].get(symbol, {}).get("type"), {})
    if function.get("kind") != "function" or function.get("has_variadic_args"):
        return "no signature"
    wanted = [*(one(name) for name in function["params"]), one(function["return_type"])]
    arguments, result = classes(signature)
    found = [*arguments, result]
    if None in wanted or (len(wanted) != len(found) and not function["params"]):
        return "no signature"
    same = len(wanted) == len(found) and all(
        a == b or (a == "char8" and b in {"int8", "uint8"}) for a, b in zip(wanted, found))
    return "same" if same else "differs"


def judge(lib, rows, found, platform, known=KNOWN):
    """What each comparison said about each function, and what is wrong with this library's table.

    found: verdicts() of the NDK headers. platform: function and signature -> platform_verdict()."""
    results, wrong = {}, []
    for symbol, signature in rows.items():
        header = found[symbol]
        if header == "differs" and known.get((lib, symbol), ("",))[0] == signature:
            header = "known difference"
        # Only where the headers say nothing. The tables come from this file, so agreeing is no second opinion.
        data = platform(symbol, signature) if header in {"not declared", "cannot compare"} else "-"
        results[symbol] = header, data
        if "differs" in (header, data):
            wrong.append(f"{lib}: {symbol}: {signature} differs from "
                         f"{'the NDK header' if header == 'differs' else 'api_arm64.json'}")
    for library, symbol in known:
        if library == lib and results.get(symbol, ("",))[0] != "known difference":
            wrong.append(f"{lib}: {symbol}: no longer the known difference: {rows.get(symbol, 'no such row')}, "
                         f"{results.get(symbol, ('not in the table',))[0]}")
    return results, wrong


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--clang", required=True, help="NDK C++ compiler for aarch64-linux-android")
    parser.add_argument("--sysroot", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True, help="Directory for the report and the compiler's messages")
    args = parser.parse_args()
    include = args.sysroot / "usr/include"
    report = ["library\tfunction\tsignature in the table\tNDK header\tapi_arm64.json (not independent)"]
    wrong, headers_said, data_said = [], collections.Counter(), collections.Counter()
    for lib, (patterns, defines) in LIBS.items():
        rows = table_rows((API / lib / TABLE).read_text())
        api = json.loads((API / lib / "proxy/api_arm64.json").read_text())
        headers = [path.relative_to(include).as_posix() for pattern in patterns for path in sorted(include.glob(pattern))
                   if not path.name.endswith("_inlines.h")]
        text, owners = source(headers, defines, rows)
        path = args.out / f"signatures-{lib}.cc"
        path.write_text(text)
        # Without -fno-spell-checking a function that the headers lack is replaced by one with a similar
        # name, and the signature of that one is compared.
        done = sp.run([args.clang, "-std=c++20", "-fsyntax-only", "-ferror-limit=0", "-fno-spell-checking",
                       "-fno-color-diagnostics", "-fno-caret-diagnostics", "-w", str(path)],
                      stdout=sp.PIPE, stderr=sp.STDOUT, text=True, timeout=600)
        path.with_suffix(".txt").write_text(done.stdout)
        results, problems = judge(lib, rows, verdicts(done.stdout, path.name, owners),
                                  lambda symbol, signature: platform_verdict(api, symbol, signature))
        wrong += problems
        report += ["\t".join((lib, symbol, rows[symbol], *said)) for symbol, said in results.items()]
        said = collections.Counter(header for header, _ in results.values())
        headers_said += said
        data_said += collections.Counter(data for _, data in results.values() if data != "-")
        print(f"{lib}: {len(rows)} signatures, {len(headers)} headers: " +
              ", ".join(f"{verdict} {n}" for verdict, n in sorted(said.items())))
    (args.out / "signatures.tsv").write_text("\n".join(report) + "\n")
    print(f"All {headers_said.total()} against the NDK headers: " +
          ", ".join(f"{verdict} {n}" for verdict, n in sorted(headers_said.items())))
    print(f"The {data_said.total()} that the headers do not settle, against api_arm64.json (not independent): " +
          ", ".join(f"{verdict} {n}" for verdict, n in sorted(data_said.items())))
    print(f"Compared with neither: {data_said['no signature']}")
    print("\n".join(wrong), file=sys.stderr)
    return bool(wrong) or not headers_said["same"]


if __name__ == "__main__":
    raise SystemExit(main())
