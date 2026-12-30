# SPDX-License-Identifier: Apache-2.0
"""Forwards that only the Digitalis tables provide: libnativehelper, the WebView support library, service notifications.

The upstream tables abort for these functions. Each case takes the row from the
actual product table, so its marshaller is the shipped one, and gives it a local
host function. The signatures below come from the AOSP headers and are compared
with the platform's own description of the ARM64 library, not with the table.
"""
import json
from pathlib import Path
import re

HERE = Path(__file__).resolve().parent
SUITE = "DISABLED_DigitalisC9Jni"
TABLES = {
    "libnativehelper": "kDigitalisExtraLibnativehelperTrampolines",
    "libwebviewchromium_plat_support": "kDigitalisExtraLibwebviewchromiumPlatSupportTrampolines",
    "libbinder_ndk": "kDigitalisExtraLibbinderNdkTrampolines",
}
ENV = "JNIEnv*"
BUFFER = "_ZN7android17GraphicBufferImpl"
CONST_BUFFER = "_ZNK7android17GraphicBufferImpl"
# Functions with a plain host side: result, then the arguments.
PLAIN = {
    "libnativehelper": {
        "jniCreateString": ("jstring", ENV, "const jchar*", "jsize"),
        "jniGetNioBufferBaseArray": ("jarray", ENV, "jobject"),
        "jniGetNioBufferBaseArrayOffset": ("jint", ENV, "jobject"),
        "jniGetNioBufferFields": ("jlong", ENV, "jobject", "jint*", "jint*", "jint*"),
        "jniGetNioBufferPointer": ("jlong", ENV, "jobject"),
        "jniLogException": ("void", ENV, "int", "const char*", "jthrowable"),
        "jniRegisterNativeMethods": ("jint", ENV, "const char*", "const JNINativeMethod*", "jint"),
        "jniThrowErrnoException": ("int", ENV, "const char*", "int"),
        "jniThrowException": ("int", ENV, "const char*", "const char*"),
        "jniThrowIOException": ("int", ENV, "int"),
        "jniThrowNullPointerException": ("int", ENV, "const char*"),
        "jniThrowRuntimeException": ("int", ENV, "const char*"),
    },
    "libwebviewchromium_plat_support": {
        BUFFER + "6CreateEii": ("int64_t", "int", "int"),
        BUFFER + "7ReleaseEl": ("void", "int64_t"),
        BUFFER + "9MapStaticEl9AwMapModePPv": ("int", "int64_t", "uint32_t", "void**"),
        BUFFER + "11UnmapStaticEl": ("int", "int64_t"),
        BUFFER + "15GetStrideStaticEl": ("uint32_t", "int64_t"),
        BUFFER + "21GetNativeBufferStaticEl": ("void*", "int64_t"),
        BUFFER + "3MapE9AwMapModePPv": ("int", "void*", "uint32_t", "void**"),
        BUFFER + "5UnmapEv": ("int", "void*"),
        BUFFER + "C2Ejj": ("void", "void*", "uint32_t", "uint32_t"),
        BUFFER + "D2Ev": ("void", "void*"),
        CONST_BUFFER + "15GetNativeBufferEv": ("void*", "void*"),
        CONST_BUFFER + "9GetStrideEv": ("uint32_t", "void*"),
        CONST_BUFFER + "9InitCheckEv": ("int", "void*"),
        "_ZN7android20RaiseFileNumberLimitEv": ("void",),
    },
    "libbinder_ndk": {
        "AServiceManager_NotificationRegistration_delete": ("void", "void*"),
    },
}
# These have a test of their own in extra_forwards_test.cc.
SPECIAL = {
    "libnativehelper": {
        "jniThrowExceptionFmt": ("int", ENV, "const char*", "const char*", "va_list"),
    },
    "libwebviewchromium_plat_support": {
        "_ZN7android19RegisterDrawFunctorEP7_JNIEnv": ("void", ENV),
        "_ZN7android21RegisterDrawGLFunctorEP7_JNIEnv": ("void", ENV),
        "_ZN7android21RegisterGraphicsUtilsEP7_JNIEnv": ("void", ENV),
    },
    "libbinder_ndk": {
        "AServiceManager_registerForServiceNotifications": ("void*", "const char*", "callback", "void*"),
    },
}
INTEGERS = {"int": (32, True), "jint": (32, True), "jsize": (32, True), "uint32_t": (32, False),
            "int64_t": (64, True), "jlong": (64, True)}
CONTROLS = {
    "negative:extra_env": {"test": f"{SUITE}.extra_wrong_receiver", "vectors": 2, "fault": "D12Env"},
    "negative:extra_swap": {"test": f"{SUITE}.extra_swapped_size", "vectors": 2, "fault": "ExtraSwap"},
}


def functions():
    return [(lib, name, signature) for lib in TABLES for group in (PLAIN, SPECIAL)
            for name, signature in group[lib].items()]


def test_name(name):
    return "extra_" + name.lstrip("_")


def cases():
    return {f"forward:{lib}:{name}": {"test": f"{SUITE}.{test_name(name)}", "vectors": 2}
            for lib, name, _ in functions()}


def product(bt, lib):
    return bt / f"android_api/digitalis_extra_proxy/digitalis_extra_{lib}_trampolines.cc"


def inputs():
    """What the generator reads besides the product tables, below android_api."""
    return [Path(lib) / "proxy/api_arm64.json" for lib in TABLES]


def check_type(types, name, wanted):
    kind = types[name]
    while kind["kind"] in ("const", "volatile", "restrict"):
        kind = types[kind["base_type"]]
    if wanted == "void":
        return name == "void"
    if wanted in INTEGERS:
        return kind["kind"] == "int" and (kind["size"], kind["signed"]) == INTEGERS[wanted]
    if wanted == "va_list":
        return (kind["kind"], kind["size"]) == ("struct", 256)
    if kind["kind"] != "pointer" or kind["size"] != 64:
        return False
    target = types[kind["pointee_type"]]
    if wanted == "callback":
        return (target["kind"] == "function" and not target["has_variadic_args"] and target["return_type"] == "void"
                and len(target["params"]) == 3 and all(types[p]["kind"] == "pointer" for p in target["params"]))
    return target["kind"] != "function"


def verify(api):
    for lib in TABLES:
        described = json.loads((api / lib / "proxy/api_arm64.json").read_text())
        types = described["types"]
        for _, name, (result, *params) in (row for row in functions() if row[0] == lib):
            declared = types[described["symbols"][name]["type"]]
            if (declared["kind"] != "function" or declared["has_variadic_args"]
                    or len(declared["params"]) != len(params)
                    or not check_type(types, declared["return_type"], result)
                    or not all(check_type(types, *pair) for pair in zip(declared["params"], params))):
                raise ValueError(f"{lib}:{name}: the ARM64 library describes another signature")


def table_source(bt, lib):
    """The product file as it is, with a lookup of its table in place of the registration at start-up."""
    text = product(bt, lib).read_text()
    registration = re.compile(r'^REGISTER_DIGITALIS_EXTRA_TRAMPOLINES\(\s*"' + lib + r'\.so"\s*,\s*' + TABLES[lib] + r"\s*\)$", re.M)
    end = "}  // namespace\n}  // namespace berberis"
    if len(registration.findall(text)) != 1 or text.count(end) != 1:
        raise ValueError(f"{lib}: registration of the extra table changed")
    for _, name, _ in (row for row in functions() if row[0] == lib):
        if len(re.findall(r'^\s*\{"' + re.escape(name) + r'",\s', text, re.M)) != 1:
            raise ValueError(f"{lib}:{name}: not exactly one row in the extra table")
    text = registration.sub("// The test looks the rows up below.", text)
    return "#include <cstring>\n" + text.replace(end, f"""}}  // namespace
TrampolineFunc C9Find_{lib}(const char* name) {{
  for (const auto& entry : {TABLES[lib]}) {{
    if (std::strcmp(entry.name, name) == 0) return entry.marshal_and_call;
  }}
  return nullptr;
}}
}}  // namespace berberis""")


def tables(bt):
    return {f"digitalis_ci_c9_extra_{lib}.cc": table_source(bt, lib) for lib in TABLES}


def plain_test(number, lib, name, signature, *, control=None):
    result, *types = signature
    has_env = types[:1] == [ENV]
    types = types[has_env:]
    formal = ", ".join(([f"{ENV} env"] if has_env else []) + [f"{t} a{i}" for i, t in enumerate(types)])
    passed = [f"a{i}" for i in range(len(types))]
    host = f"extra_host_{number}"
    lines = []
    if control is None:
        observed = ", ".join([str(number), *(["env"] if has_env else []), *passed])
        lines.append(f"{result} {host}({formal}) {{ return {'Ordinary' if has_env else 'Flat'}<{result}>({observed}); }}")
    test = test_name(name) if control is None else CONTROLS[control]["test"].partition(".")[2]
    guest = [f"guest_env[{'1-v' if control == 'negative:extra_env' else 'v'}]"] if has_env else []
    order = list(reversed(passed)) if control == "negative:extra_swap" else passed
    lines += [f"TEST({SUITE},{test}) {{", "  Init();", "  for(int v=0;v<2;++v) {", "    Reset(v);"]
    # Out parameters and structures are only passed on, so any owned address will do.
    lines += [f"    auto a{i}=Argument<{t}>({i});" for i, t in enumerate(types)]
    lines += ["    Frame frame;", *(f"    frame.Put({value});" for value in guest + order),
              f'    const auto call=C9Find_{lib}("{name}");', "    ASSERT_NE(call,nullptr);",
              f"    call(AsHostCode(&{host}),&frame.state);",
              f"    Words e={'Expect(' if has_env else 'FlatWords('}{', '.join([str(number), *passed])});",
              "    Words a=observed;", "    e.push_back(1); a.push_back(calls);",
              f"    e.push_back({'0' if result == 'void' else f'Bits(Result<{result}>())'}); a.push_back(frame.Result<{result}>());",
              f'    Receipt("{control or f"forward:{lib}:{name}"}",v,e,a);', "  }", "}"]
    return "\n".join(lines)


def source(api, slots):
    """Test code for the JNI fixture. slots: function of the JNI table -> number its fake host function records."""
    verify(api)
    out = ["}  // namespace jni", "}  // namespace berberis::c9", "namespace berberis {",
           *(f"TrampolineFunc C9Find_{lib}(const char* name);" for lib in TABLES), "}  // namespace berberis",
           "namespace berberis::c9 {", "namespace jni {", "namespace extra {"]
    text = (HERE / "extra_forwards_test.cc").read_text()
    for name in ("ExceptionCheck", "ExceptionClear", "FindClass", "DeleteLocalRef"):
        text = text.replace(f"@{name}@", str(slots[name]))
    out.append(text)
    plain = [(lib, name, signature) for lib, name, signature in functions() if name in PLAIN[lib]]
    for number, row in enumerate(plain, 1001):
        out.append(plain_test(number, *row))
        if row[1] == "jniThrowException":
            out.append(plain_test(number, *row, control="negative:extra_env"))
        if row[1] == BUFFER + "6CreateEii":
            out.append(plain_test(number, *row, control="negative:extra_swap"))
    text = "\n".join([*out, "}  // namespace extra"])
    if "@" in text:
        raise ValueError("Unfilled place in the extra forwards fixture")
    return text
