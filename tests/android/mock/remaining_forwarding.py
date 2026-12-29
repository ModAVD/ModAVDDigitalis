#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""CI-only ordinary local callback and aggregate-return fixtures.

The callable registrations and typed callback shapes are verified against the
prepared source and ARM64 API declarations. No real service or device is used.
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
from custom_forwarding import one, insert, api_function
from forwarding import LIBS
from d12_callbacks import EXTRA as D12_EXTRA, ALL_KEYS as D12_PLAIN
import d12_camera
import d12_audio
import d12_heap
import d12_thermal
import d12_shared_camera
import d12_extended_camera
import d12_known
D12_CALLBACKS = (D12_PLAIN | d12_camera.KEYS | d12_thermal.KEYS | d12_shared_camera.KEYS
                 | d12_extended_camera.KEYS)
D12_KEYS = D12_CALLBACKS | set(d12_audio.ALL) | set(d12_heap.CASES)
D12_SOURCES = [d12_camera.SRC,d12_thermal.SRC,d12_shared_camera.SRC,d12_extended_camera.SRC,
               d12_heap.SRC,*d12_audio.SOURCES]

WORDS = 65
# Per callback: argument carrying the owned record, and actual outer user-data
# index if the public registration has one. Otherwise the fake host supplies
# its own valid local stand-in. The registered typed signature is read from
# source, independently checked against the public metadata.
NORMAL = {
    "libaaudio": {
        "AAudioStreamBuilder_setDataCallback": [(1, 2)],
        "AAudioStreamBuilder_setErrorCallback": [(1, 2)],
        "AAudioStreamBuilder_setPartialDataCallback": [(1, 2)],
        "AAudioStreamBuilder_setPresentationEndCallback": [(1, 2)],
        "AAudioStreamBuilder_setRoutingChangedCallback": [(1, 2)],
    },
    "libmediandk": {
        "AMediaCodec_setOnFrameRenderedCallback": [(1, 2)],
        "AMediaDataSource_setGetAvailableSize": [(0, None)],
        "AMediaDrm_setOnEventListener": [(0, None)],
        "AMediaDrm_setOnExpirationUpdateListener": [(0, None)],
        "AMediaDrm_setOnKeysChangeListener": [(0, None)],
    },
    "libcamera2ndk": {
        "ACameraCaptureSession_setWindowPreparedCallback": [(0, 1)],
    },
    "libbinder_ndk": {
        "AIBinder_Class_define": [(0, None), (0, None), (0, None)],
        "AIBinder_Class_setOnDump": [(0, None)],
        "AIBinder_DeathRecipient_new": [(0, None)],
        "AIBinder_DeathRecipient_setOnUnlinked": [(0, None)],
        "AIBinder_FrozenStateChangeCallback_new": [(0, None), (0, None)],
        "AServiceManager_forEachDeclaredInstance": [(1, 1)],
        "AServiceManager_getUpdatableApexName": [(1, 1)],
        "AServiceManager_setActiveServicesCallback": [(1, 1)],
    },
    "libneuralnetworks": {},
}
for _lib, _group in D12_EXTRA.items():
    if set(NORMAL.get(_lib, {})) & set(_group):
        raise ValueError(f"duplicate D12 callback binding: {_lib}")
    NORMAL.setdefault(_lib, {}).update(_group)
MEDIA = ("AImageReader_setImageListener", "AImageReader_setBufferRemovedListener",
         "AMediaCodec_setAsyncNotifyCallback", "AMediaDataSource_setClose",
         "AMediaDataSource_setGetSize", "AMediaDataSource_setReadAt")
CAMERA = ("ACameraManager_registerAvailabilityCallback",
          "ACameraManager_unregisterAvailabilityCallback")
AGGREGATE = "forward:libc:native_bridge_mallinfo"
CAMERA_REGISTER = "forward:libcamera2ndk:ACameraManager_registerAvailabilityCallback"
# Receipt length word, five outer words, then two 11-word callback records.
# Last word of each record is the guest-written function ID.
CAMERA_ID_INDEXES = (16, 27)
CAMERA_IDS = (0x201, 0x202)
CAMERA_NEGATIVES = {
    "CameraIdentitySwapNegative": (0x202, 0x201),
    "CameraIdentityDuplicateNegative": (0x201, 0x201),
}
HEADER = "digitalis_ci_remaining_callback_common.h"
NORMAL_FILES = [f"digitalis_ci_remaining_{lib}.cc" for lib, group in NORMAL.items() if group]
SPECIAL_FILES = ["digitalis_ci_remaining_media.cc", "digitalis_ci_remaining_camera.cc",
                 "digitalis_ci_remaining_aggregate.cc"]
FILES = [HEADER] + NORMAL_FILES + SPECIAL_FILES + D12_SOURCES
WIDTHS = {"int8_t": (8, True), "uint8_t": (8, False), "int16_t": (16, True),
          "uint16_t": (16, False), "int32_t": (32, True), "uint32_t": (32, False),
          "int64_t": (64, True), "uint64_t": (64, False), "size_t": (64, False)}


def cases():
    result = {f"forward:{lib}:{name}": {"suite": "DISABLED_DigitalisOrdinaryCallback",
                                       "test": name, "vectors": 2, "words": WORDS}
              for lib, group in NORMAL.items() for name in group}
    for lib, group in (("libmediandk", MEDIA), ("libcamera2ndk", CAMERA)):
        result.update({f"forward:{lib}:{name}": {"suite": "DISABLED_DigitalisOrdinaryCallback",
                                               "test": name, "vectors": 2, "words": WORDS}
                       for name in group})
    result[AGGREGATE] = {"suite": "DISABLED_DigitalisOrdinaryCallback",
                         "test": "native_bridge_mallinfo", "vectors": 2, "words": WORDS}
    return {key: value for key, value in result.items() if key not in D12_CALLBACKS}


def attempt_cases():
    # Everything this job runs. A D12 case counts as tested only once
    # checked.txt lists it; receipts() then takes it from its raw output.
    return cases() | {key: {"suite": "DISABLED_DigitalisOrdinaryCallback",
                            "test": key.split(":")[-1], "vectors": 2, "words": WORDS}
                      for key in D12_CALLBACKS} | {
        k: {"suite": "DISABLED_DigitalisOrdinaryCallback", "test": n, "vectors": 2, "words": WORDS}
        for k,n in (d12_audio.ALL | d12_heap.CASES).items()}


def callback_keys():
    return set(cases()) - {AGGREGATE}


def selected():
    return set(cases())


def parse_signature(text, prefix):
    if not text.startswith(prefix):
        raise ValueError(f"Unexpected callback signature prefix: {text}")
    pos = len(prefix)
    level = 1
    start = pos
    args = []
    end = None
    for i in range(pos, len(text)):
        c = text[i]
        if c == "(":
            level += 1
        elif c == ")":
            level -= 1
            if level == 0:
                if text[start:i].strip(): args.append(text[start:i].strip())
                end = i
                break
        elif c == "," and level == 1:
            args.append(text[start:i].strip())
            start = i + 1
    if end is None or not text[end + 1:].startswith(" -> "):
        raise ValueError(f"Unexpected callback signature return: {text}")
    result = text[end + 5:].strip()
    if args == ["void"]: args = []
    return args, result


def unqualified(abi, type_name):
    dtype = abi["types"][type_name]
    # The published ABI describes top-level cv qualification separately.
    # A qualified pointer is still passed as an address; retain its width
    # and underlying kind rather than mistaking it for another scalar.
    seen = {type_name}
    while dtype["kind"] in ("const", "volatile", "restrict"):
        underlying = dtype["base_type"]
        base = abi["types"][underlying]
        # Opaque public handles (incomplete pointees) do not have a size;
        # the source describes their qualified forms with size 0. Only
        # their enclosing pointer needs an exact 64-bit size.
        width = base.get("size", 0) if base["kind"] == "incomplete" else base["size"]
        if underlying in seen or width != dtype["size"]:
            raise ValueError(f"Invalid qualified ABI type: {type_name}")
        seen.add(underlying)
        dtype = base
    return dtype


def verify_type(abi, type_name, expected):
    dtype = unqualified(abi,type_name)
    if expected == "void":
        valid = type_name == "void"
    elif expected == "void*":
        valid = dtype["kind"] == "pointer" and dtype["size"] == 64 and \
                unqualified(abi,dtype["pointee_type"])["kind"] != "function"
    else:
        size, signed = WIDTHS[expected]
        valid = dtype["kind"] == "int" and dtype["size"] == size and dtype["signed"] == signed
    if not valid:
        raise ValueError(f"Public scalar callback ABI differs: {type_name} / {expected}")


def verify_normal(api, name, args, result, callbacks):
    decl = api_function(api, name)
    if len(args) != len(decl["params"]):
        raise ValueError(f"Outer callback arity differs: {name}")
    verify_type(api, decl["return_type"], result)
    for i, typ in enumerate(args):
        actual = decl["params"][i]
        if i not in callbacks:
            verify_type(api, actual, typ)
            continue
        cb_args, cb_result, cookie, context = callbacks[i]
        pointer = unqualified(api,actual)
        target = unqualified(api,pointer["pointee_type"])
        if (pointer["kind"] != "pointer" or pointer["size"] != 64 or target["kind"] != "function"
                or target["has_variadic_args"] or len(target["params"]) != len(cb_args)):
            raise ValueError(f"Public callback signature differs: {name}")
        verify_type(api, target["return_type"], cb_result)
        for actual_arg, expected in zip(target["params"], cb_args):
            verify_type(api, actual_arg, expected)
        if cb_args[cookie] != "void*" or (context is not None and args[context] != "void*"):
            raise ValueError(f"Ordinary callback context is not a pointer: {name}")


def normal_rows(table, abi, lib, overrides):
    found = {}
    for symbol, mapping in NORMAL[lib].items():
        if symbol in overrides.get(lib, set()):
            raise ValueError(f"Unexpected ordinary callback override: {lib}:{symbol}")
        expression = one(rf'^\s*\{{"{symbol}",\s*(GetTrampolineFunc<.*>\(\)),\s*'
                         r'reinterpret_cast<void\*>\(NULL\)\s*\},',
                         table, symbol + " real typed registration", re.M)
        args, ret = parse_signature(expression.removeprefix("GetTrampolineFunc<").removesuffix(">()"), "auto(")
        callbacks = {}
        for i, arg in enumerate(args):
            if arg.startswith("auto(*)("):
                cb_args, cb_ret = parse_signature(arg, "auto(*)(")
                if len(callbacks) >= len(mapping):
                    raise ValueError(f"New ordinary callback parameter: {symbol}")
                cookie, context = mapping[len(callbacks)]
                callbacks[i] = (cb_args, cb_ret, cookie, context)
        if len(callbacks) != len(mapping) or not callbacks:
            raise ValueError(f"Wrong callback parameter count: {symbol}")
        if len(args) > 8:
            raise ValueError(f"Ordinary fixture needs bounded register arguments: {symbol}")
        verify_normal(abi, symbol, args, ret, callbacks)
        found[symbol] = expression, args, ret, callbacks
    return found


def normal_source(rows, lib):
    pieces = ['#include "' + HEADER + '"', 'namespace berberis { namespace {']
    for row_index, (name, (expression, args, ret, callbacks)) in enumerate(rows.items()):
        # Distinct bounded IDs for each emitted recorder in all generated TUs.
        recorder_base = 0x1000 + (list(NORMAL).index(lib) + 1) * 0x100 + row_index * 8
        new = f"forward:{lib}:{name}" in D12_CALLBACKS
        by_context = {ctx: j for j, (_, _, _, ctx) in enumerate(callbacks.values()) if ctx is not None}
        aliases = {i: f"Cb_{name}_{j}" for j, i in enumerate(callbacks)}
        for i, (ca, cr, _, _) in callbacks.items():
            pieces.append(f"using {aliases[i]} = {cr} (*)({', '.join(ca)});")
        formal = ", ".join(f"{aliases.get(i, arg)} a{i}" for i, arg in enumerate(args))
        pieces.extend([f"{ret} Fake_{name}({formal}) {{", "  ++cb_outer_calls;",
                       "  cb_outer_observed = {" + ", ".join(f"a{i} != nullptr" if i in callbacks else
                                                            f"CallbackWord(a{i})" for i in range(len(args))) + "};"])
        for j, (i, (ca, cr, cookie, ctx)) in enumerate(callbacks.items()):
            context = f"a{ctx}" if ctx is not None else f"cb_records[{j}]"
            if new:
                guard = f"a{i}"
                if name == "AChoreographer_postFrameCallback64":
                    guard += ' && !std::getenv("DIGITALIS_D12_DROP_EVENT")'
                pieces.append(f"  if ({guard}) FireOrdinaryCallback<{cookie}>(a{i}, {j}, {context});")
            else:
                pieces.append(f"  FireOrdinaryCallback<{cookie}>(a{i}, {j}, {context});")
        if ret != "void":
            pieces.append(f"  return CallbackResult<{ret}>(6);")
        pieces += ["}", f"TEST_F(DISABLED_DigitalisOrdinaryCallback, {name}) {{"]
        for j, (ca, cr, cookie, _) in enumerate(callbacks.values()):
            params = ", ".join([str(cookie), cr] + ca)
            pieces.append(f"  const auto recorder{j} = MakeOrdinaryRecorder<{params}>({recorder_base + j + 1});")
        pieces += ["  for (int v = 0; v < 2; ++v) {", "    ResetOrdinaryCallbacks(v);",
                   "    ThreadState state{};"]
        for j, (_, cr, _, _) in enumerate(callbacks.values()):
            pieces += [f"    ASSERT_NE(NewCallbackRecord<{cr}>({j}), nullptr);"]
        expected = ["1ULL"]
        for i, arg in enumerate(args):
            if i in callbacks:
                j = list(callbacks).index(i)
                pieces.append(f"    state.cpu.x[{i}] = recorder{j};")
                expected.append("1")
            elif i in by_context:
                j = by_context[i]
                pieces.append(f"    state.cpu.x[{i}] = CallbackWord(cb_records[{j}]);")
                expected.append(f"CallbackWord(cb_records[{j}])")
            else:
                value = f"CallbackValue<{arg}>({i})"
                pieces.append(f"    state.cpu.x[{i}] = CallbackWord({value});")
                if arg in WIDTHS and WIDTHS[arg][0] == 32:
                    pieces.append(f"    state.cpu.x[{i}] |= 0xddaabbcc00000000ULL;")
                expected.append(f"CallbackWord({value})")
        pieces += ["    CallbackWords expected{" + ", ".join(expected) + "};"]
        for j, (ca, cr, cookie, _) in enumerate(callbacks.values()):
            params = ", ".join([str(cookie), cr] + ca)
            pieces.append(f"    AppendExpectedCallback<{params}>(expected, {j}, {recorder_base + j + 1});")
        pieces.append(f"    expected.push_back({'0' if ret == 'void' else f'CallbackWord(CallbackResult<{ret}>(6))'});")
        pieces += [f"    const auto binding = {expression};", "    ASSERT_NE(binding.func, nullptr);",
                   f"    binding.func(AsHostCode(Fake_{name}), &state);",
                   "    CallbackWords actual{cb_outer_calls};",
                   "    actual.insert(actual.end(), cb_outer_observed.begin(), cb_outer_observed.end());"]
        for j in range(len(callbacks)):
            pieces.append(f"    AppendActualCallback(actual, {j});")
        pieces += [f"    actual.push_back({'0' if ret == 'void' else 'state.cpu.x[0]'});",
                   f'    OrdinaryReceipt("forward:{lib}:{name}", expected, actual);',
                   "  }"]
        if new:
            pieces += ["  ResetOrdinaryCallbacks(0);", "  ThreadState empty{};"]
            for i, typ in enumerate(args):
                if i not in callbacks:
                    pieces.append(f"  empty.cpu.x[{i}] = CallbackWord(CallbackValue<{typ}>({i}));")
            pieces += [f"  {expression}.func(AsHostCode(Fake_{name}), &empty);",
                       "  ASSERT_EQ(cb_outer_calls, 1u);", f"  ASSERT_EQ(cb_outer_observed.size(), {len(args)}u);"]
            for i in callbacks:
                pieces.append(f"  EXPECT_EQ(cb_outer_observed[{i}], 0u);")
            pieces.append(f'  std::printf("D12_NULL {name} %u\\n", unsigned(cb_outer_calls));')
        pieces += ["}", ""]
    return "\n".join(pieces + ["} }", ""])


def check_struct(api, name, size, fields):
    decl = api["types"][name]
    actual = [(f["name"], f["offset"]) for f in decl["fields"]]
    if decl["kind"] != "struct" or decl["size"] != size or actual != fields:
        raise ValueError(f"Public ordinary structure layout differs: {name}")
    return decl


def verify_callback_type(abi, type_name, args, result):
    pointer = abi["types"][type_name]
    target = abi["types"][pointer["pointee_type"]]
    if (pointer["kind"] != "pointer" or pointer["size"] != 64 or target["kind"] != "function"
            or target["has_variadic_args"] or len(target["params"]) != len(args)):
        raise ValueError(f"Unexpected public ordinary callback: {type_name}")
    verify_type(abi, target["return_type"], result)
    for actual, expected in zip(target["params"], args):
        verify_type(abi, actual, expected)


def media_source(api_root, overrides):
    proxy = api_root / "libmediandk/proxy"
    abi = json.loads((proxy / "api_arm64.json").read_text())
    fields = {
        "struct AImageReader_ImageListener": (128, [("context", 0), ("onImageAvailable", 64)]),
        "struct AImageReader_BufferRemovedListener": (128, [("context", 0), ("onBufferRemoved", 64)]),
        "struct AMediaCodecOnAsyncNotifyCallback": (256, [("onAsyncInputAvailable", 0),
            ("onAsyncOutputAvailable", 64), ("onAsyncFormatChanged", 128), ("onAsyncError", 192)]),
        "struct AMediaCodecBufferInfo": (192, [("offset", 0), ("size", 32),
                                             ("presentationTimeUs", 64), ("flags", 128)]),
    }
    declarations = {name: check_struct(abi, name, size, shape)
                    for name, (size, shape) in fields.items()}
    for name, params in (
            ("struct AImageReader_ImageListener", ["void*", "void*"]),
            ("struct AImageReader_BufferRemovedListener", ["void*", "void*", "void*"])):
        verify_type(abi, declarations[name]["fields"][0]["type"], "void*")
        verify_callback_type(abi, declarations[name]["fields"][1]["type"], params, "void")
    callback_shapes = (
        ["void*", "void*", "int32_t"],
        ["void*", "void*", "int32_t", "void*"],
        ["void*", "void*", "void*"],
        ["void*", "void*", "uint32_t", "int32_t", "void*"],
    )
    for field, shape in zip(declarations["struct AMediaCodecOnAsyncNotifyCallback"]["fields"], callback_shapes):
        verify_callback_type(abi, field["type"], shape, "void")
    for field, typ in zip(declarations["struct AMediaCodecBufferInfo"]["fields"],
                          ["int32_t", "int32_t", "int64_t", "uint32_t"]):
        verify_type(abi, field["type"], typ)
    for name, ca, cr in (
            ("AMediaDataSource_setClose", ["void*"], "void"),
            ("AMediaDataSource_setGetSize", ["void*"], "int64_t"),
            ("AMediaDataSource_setReadAt", ["void*", "int64_t", "void*", "uint64_t"], "int64_t")):
        decl = api_function(abi, name)
        if len(decl["params"]) != 2 or decl["return_type"] != "void":
            raise ValueError(f"Unexpected data source registration: {name}")
        verify_type(abi, decl["params"][0], "void*")
        verify_callback_type(abi, decl["params"][1], ca, cr)
    # Check media outer declaration kinds separately from the callback fields.
    for name, arity in (("AImageReader_setImageListener", 2),
                        ("AImageReader_setBufferRemovedListener", 2),
                        ("AMediaCodec_setAsyncNotifyCallback", 3)):
        decl = api_function(abi, name)
        if len(decl["params"]) != arity:
            raise ValueError(f"Unexpected media outer arity: {name}")
        verify_type(abi, decl["params"][0], "void*")
        if arity == 3:
            if decl["params"][1] != "struct AMediaCodecOnAsyncNotifyCallback":
                raise ValueError("Unexpected by-value media callback structure")
            verify_type(abi, decl["params"][2], "void*")
        else:
            verify_type(abi, decl["params"][1], "void*")
        verify_type(abi, decl["return_type"], "uint32_t")
    table = array(cpp_text(api_root / "libmediandk" / TABLE), "KnownTrampoline", "kKnownTrampolines")
    source = (proxy / "media_trampolines.cc").read_text()
    wrappers = []
    for name in MEDIA:
        thunk = "DoCustomTrampoline_" + name
        one(rf'\{{\s*"{name}"\s*,\s*{thunk}\s*,\s*reinterpret_cast<void\*>\(DoBadThunk\)\s*\}}',
            table, name + " actual registration")
        if name in overrides.get("libmediandk", set()):
            raise ValueError(f"Unexpected media override: {name}")
        active = source
        if name == "AMediaCodec_setAsyncNotifyCallback":
            active = one(r"^#else /\* defined\(NATIVE_BRIDGE_GUEST_ARCH_ARM\) \*/\s*(.*?)"
                         r"^#endif /\* defined\(NATIVE_BRIDGE_GUEST_ARCH_ARM\) \*/", source,
                         name + " ARM64 body")
        wrappers.append(one(rf"^void {thunk}\([^{{}}]*\)\s*\{{.*?^\}}", active, name + " real wrapper"))
    return insert((HERE / "remaining_media_test.cc").read_text(), "// @MEDIA_WRAPPERS@", "\n\n".join(wrappers))


def camera_source(api_root, overrides):
    lib = "libcamera2ndk"
    proxy = api_root / lib / "proxy"
    abi = json.loads((proxy / "api_arm64.json").read_text())
    data = check_struct(abi, "struct ACameraManager_AvailabilityListener", 192,
                        [("context", 0), ("onCameraAvailable", 64), ("onCameraUnavailable", 128)])
    verify_type(abi, data["fields"][0]["type"], "void*")
    for f in data["fields"][1:]:
        verify_callback_type(abi, f["type"], ["void*", "void*"], "void")
    table = array(cpp_text(api_root / lib / TABLE), "KnownTrampoline", "kKnownTrampolines")
    source = (proxy / "android_camera_trampolines.cc").read_text()
    helper = one(r"^ACameraManager_AvailabilityCallbacks\* ToHostACameraManager_AvailabilityCallbacks"
                 r"\([^{}]*\)\s*\{.*?^\}", source, "actual availability helper")
    wrappers = [helper]
    fixture = (HERE / "remaining_camera_test.cc").read_text()
    for name in CAMERA:
        thunk = "DoThunk_" + name
        decl = api_function(abi, name)
        if len(decl["params"]) != 2:
            raise ValueError(f"Unexpected camera outer declaration: {name}")
        for param in decl["params"]:
            verify_type(abi, param, "void*")
        verify_type(abi, decl["return_type"], "uint32_t")
        expression = one(rf'\{{\s*"{name}"\s*,\s*(GetTrampolineFunc<auto\(void\*, void\*\) -> '
                         rf'uint32_t>\(\))\s*,\s*reinterpret_cast<void\*>\({thunk}\)\s*\}}',
                         table, name + " actual thunk registration")
        if name in overrides.get(lib, set()):
            raise ValueError(f"Unexpected camera override: {name}")
        wrappers.append(one(rf"^camera_status_t {thunk}\([^{{}}]*\)\s*\{{.*?^\}}",
                            source, name + " real thunk"))
        marker = "UNREGISTER" if "_unregister" in name else "REGISTER"
        fixture = insert(fixture, f"/* @CAMERA_{marker}_PRIMARY@ */", expression)
    return insert(fixture, "// @CAMERA_WRAPPERS@", "\n\n".join(wrappers))


def aggregate_source(api_root, overrides):
    proxy = api_root / "libc/proxy"
    abi = json.loads((proxy / "api_arm64.json").read_text())
    decl = api_function(abi, "mallinfo")
    if decl["params"] or decl["return_type"] != "struct mallinfo":
        raise ValueError("Unexpected bionic mallinfo return ABI")
    fields = ("arena", "ordblks", "smblks", "hblks", "hblkhd", "usmblks", "fsmblks",
              "uordblks", "fordblks", "keepcost")
    data = check_struct(abi, "struct mallinfo", 640, [(n, 64*i) for i, n in enumerate(fields)])
    for field in data["fields"]:
        verify_type(abi, field["type"], "uint64_t")
    table = array(cpp_text(api_root / "libc" / TABLE), "KnownTrampoline", "kKnownTrampolines")
    one(r'\{\s*"native_bridge_mallinfo"\s*,\s*DoCustomTrampoline_native_bridge_mallinfo\s*,'
        r'\s*reinterpret_cast<void\*>\(DoBadThunk\)\s*\}', table, "actual aggregate registration")
    if "native_bridge_mallinfo" in overrides.get("libc", set()):
        raise ValueError("Unexpected aggregate override")
    source = (proxy / "malloc_translation.cc").read_text()
    wrapper = one(r"^void DoCustomTrampoline_native_bridge_mallinfo\([^{}]*\)\s*\{.*?^\}",
                  source, "actual aggregate return wrapper")
    return insert((HERE / "remaining_aggregate_test.cc").read_text(), "// @AGGREGATE_WRAPPER@", wrapper)


def variadic_inventory(api_root):
    # Source inventory only: never invent callable variadic primary tests from
    # guest-only exported symbols. Retain all actual pending keys.
    result = {}
    for lib in LIBS:
        abi = json.loads((api_root / lib / "proxy/api_arm64.json").read_text())
        public = {name for name, sym in abi["symbols"].items()
                  if abi["types"][sym["type"]].get("has_variadic_args")}
        table = array(cpp_text(api_root / lib / TABLE), "KnownTrampoline", "kKnownTrampolines")
        primary = dict(re.findall(r'^\s*\{\s*"([^"]+)"\s*,\s*([^,\n]+)', table, re.M))
        registered = public & primary.keys()
        stubs = {name for name in registered if primary[name].strip() == "DoBadTrampoline"}
        result[lib] = {"public": len(public), "registered_stubs": sorted(stubs),
                       "callable_primary": sorted(registered - stubs)}
    return result


def add_test_sources(text):
    marker = '    name: "libberberis_digitalis_extra_proxy_arm64_unit_tests",'
    if text.count(marker) != 1:
        raise ValueError("Ordinary callback host test module changed")
    before, tail = text.split(marker)
    body, end, rest = tail.partition("\n}\n")
    if not end:
        raise ValueError("Malformed ordinary callback host test module")
    anchor = '        "digitalis_ci_custom_window_test.cc",'
    body = insert(body, anchor, anchor + "\n" +
                  "\n".join(f'        "{n}",' for n in NORMAL_FILES + SPECIAL_FILES + D12_SOURCES))
    headers = '    include_dirs: ['
    wilhelm = '"frameworks/wilhelm/include"'
    if headers in body:
        body = insert(body, headers, headers + "\n        " + wilhelm + ",")
    else:
        body += "\n" + headers + wilhelm + "],"
    return before + marker + body + end + rest


def prepare(top, out):
    bt = top / "frameworks/libs/binary_translation"
    api = top / "frameworks/libs/native_bridge_support/android_api"
    _, overrides = extra_tables(bt)
    files = {HEADER: (HERE / "remaining_callback_common.h").read_text()}
    for lib, group in NORMAL.items():
        table = array(cpp_text(api / lib / TABLE), "KnownTrampoline", "kKnownTrampolines")
        abi = json.loads((api / lib / "proxy/api_arm64.json").read_text())
        if not group:
            # NeuralNetworks has no normal registered callback signature at
            # this pin. A changed catalog must be reviewed, not silently counted.
            if re.search(r'GetTrampolineFunc<.*auto\(\*\)', table):
                raise ValueError(f"New ordinary callback in {lib}; review inventory")
            print(f"{lib}: no ordinary callback registration")
            continue
        found = normal_rows(table, abi, lib, overrides)
        files[f"digitalis_ci_remaining_{lib}.cc"] = normal_source(found, lib)
    files[SPECIAL_FILES[0]] = media_source(api, overrides)
    files[SPECIAL_FILES[1]] = camera_source(api, overrides)
    files[SPECIAL_FILES[2]] = aggregate_source(api, overrides)
    files[d12_camera.SRC] = d12_camera.source(api, overrides)
    files[d12_shared_camera.SRC] = d12_shared_camera.source(api,bt)
    files[d12_extended_camera.SRC] = d12_extended_camera.source(api, overrides)
    files[d12_thermal.SRC] = d12_thermal.source(api,top)
    files[d12_heap.SRC] = d12_heap.source(api)
    files.update(d12_audio.sources(api))
    dst = bt / "android_api/digitalis_extra_proxy"
    hashes = {}
    for name, source in files.items():
        (dst / name).write_text(source)
        hashes[name] = hashlib.sha256(source.encode()).hexdigest()
    bp = dst / "Android.bp"
    bp.write_text(add_test_sources(bp.read_text()))
    varargs = variadic_inventory(api)
    print("Ordinary variance inventory: " + json.dumps(varargs, sort_keys=True))
    out.write_text(json.dumps({"cases": attempt_cases(), "fixture_sha256": hashes,
                               "variadic_inventory": varargs}, indent=2) + "\n")
    print(f"Remaining ordinary callbacks/aggregate: {len(cases())} keys, {2*len(cases())} vectors")


def read_manifest(path):
    plan = json.loads(path.read_text())
    hashes = plan["fixture_sha256"]
    if (plan["cases"] != attempt_cases() or set(hashes) != set(FILES)
            or any(not re.fullmatch(r"[a-f0-9]{64}", digest) for digest in hashes.values())):
        raise ValueError("Compiled ordinary callback fixtures differ from selected cases")
    return plan


def parse_vectors(raw, key):
    spec = attempt_cases()[key]
    found = {}
    for line in raw.splitlines():
        if not line.startswith("C_REMAIN\t"):
            continue
        cols = line.split("\t")
        if (len(cols) != 5 or cols[1] != key or cols[2] not in {"0", "1"}
                or cols[2] in found
                or any(not re.fullmatch(r"(?:[0-9a-f]+,)+", c) for c in cols[3:])):
            raise ValueError(f"Malformed ordinary callback receipt: {key}")
        values = [[int(x, 16) for x in c.rstrip(",").split(",")] for c in cols[3:]]
        for vector in values:
            if len(vector) != WORDS or not 1 <= vector[0] < WORDS or any(vector[1 + vector[0]:]):
                raise ValueError(f"Incomplete or ambiguous callback values: {key}")
        found[cols[2]] = values
    if set(found) != {"0", "1"}:
        raise ValueError(f"Missing ordinary callback vectors: {key}")
    return [found[i][0] for i in ("0", "1")], [found[i][1] for i in ("0", "1")]


def parse_case(raw, key):
    expected, actual = parse_vectors(raw, key)
    spec = attempt_cases()[key]
    passage = f"{spec['suite']}.{spec['test']}"
    if not re.search(r"^\[\s*OK\s*\] " + re.escape(passage) + r" \(", raw, re.M):
        raise ValueError(f"Actual ordinary callback GTest passage absent: {key}")
    if (key in D12_CALLBACKS or key in d12_audio.CB) and raw.splitlines().count(f"D12_NULL {spec['test']} 1") != 1:
        raise ValueError(f"Missing/null callback delivery observation: {key}")
    return expected, actual


def verify_camera_negative(raw, returncode, test):
    # These are genuine negative executions of the original camera wrapper;
    # only the fake host delivery order is changed. Demand a failed GTest
    # and precisely the two expected distinct/duplicate recorder IDs, not
    # merely a crash, any other failed field, or a parser failure.
    observed_ids = CAMERA_NEGATIVES[test]
    passage = f"{cases()[CAMERA_REGISTER]['suite']}.{test}"
    if returncode != 1 or not re.search(r"^\[\s*FAILED\s*\] " + re.escape(passage) + r" \(", raw, re.M):
        raise ValueError(f"Camera identity control did not fail as expected: {test}")
    expected, actual = parse_vectors(raw, CAMERA_REGISTER)
    for reference, observed in zip(expected, actual):
        if reference[0] != 30 or observed[0] != 30:
            raise ValueError(f"Unexpected camera identity control receipt shape: {test}")
        if tuple(reference[i] for i in CAMERA_ID_INDEXES) != CAMERA_IDS:
            raise ValueError(f"Camera identity control lacks independent slot expectations: {test}")
        wrong = reference.copy()
        for i, function_id in zip(CAMERA_ID_INDEXES, observed_ids):
            wrong[i] = function_id
        if reference == wrong or observed != wrong:
            raise ValueError(f"Camera identity control differs outside the exact ID fields: {test}")


def run_camera_negatives(binary, env, out):
    passed = 0
    suite = cases()[CAMERA_REGISTER]["suite"]
    for test in CAMERA_NEGATIVES:
        log = out / (test + ".txt")
        try:
            proc = sp.run([str(binary), "--gtest_color=no", "--gtest_also_run_disabled_tests",
                           f"--gtest_filter={suite}.{test}"], cwd=binary.parent, env=env,
                          text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT, timeout=30)
            log.write_text(proc.stdout)
            verify_camera_negative(proc.stdout, proc.returncode, test)
            print(f"{test}: rejected exact guest-recorder identity mismatch")
            passed += 1
        except (ValueError, OSError, sp.SubprocessError) as error:
            if not log.is_file():
                prefix = getattr(error, "output", None) or ""
                if isinstance(prefix, bytes):
                    prefix = prefix.decode(errors="replace")
                log.write_text(prefix + "\n" + str(error))
            print(f"{test}: {error}", file=sys.stderr)
    print(f"Camera identity negative controls: {passed}/{len(CAMERA_NEGATIVES)}")
    return passed == len(CAMERA_NEGATIVES)


def d12_result(raw, key, exit_code):
    """Status and receipt of a D12 case. It is right only with its null-callback line too."""
    spec = attempt_cases()[key]
    status, receipt = d12_known.host_result(raw, "C_REMAIN", key, f"{spec['suite']}.{spec['test']}",
                                            spec["vectors"], exit_code)
    if status == "observed":
        parse_case(raw, key)
    return status, receipt


def run(root, manifest, out):
    plan = read_manifest(manifest)
    known, known_sha = d12_known.load()
    d12_rows = {}
    out.mkdir(parents=True, exist_ok=True)
    (out / "manifest.json").write_text(json.dumps(plan, indent=2) + "\n")
    binary = root / "bin/berberis_arm64_host_tests"
    env = dict(os.environ, LD_LIBRARY_PATH=str(root / "lib64"))
    statuses = {}
    for key, spec in attempt_cases().items():
        name = f"{spec['suite']}.{spec['test']}"
        log = out / (name + ".txt")
        try:
            proc = sp.run([str(binary), "--gtest_color=no", "--gtest_also_run_disabled_tests",
                           f"--gtest_filter={name}"], cwd=binary.parent, env=env,
                          text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT, timeout=30)
            log.write_text(proc.stdout)
            if key in D12_KEYS:
                row = d12_rows[key] = {"exit": proc.returncode}
                if key == d12_camera.SHARED_KEY and proc.returncode == 0:
                    row["fields"] = {d12_camera.SHARED_FIELD: d12_camera.shared_field(proc.stdout)}
                    print(f"{key}: {d12_camera.SHARED_FIELD} reached the host "
                          f"{row['fields'][d12_camera.SHARED_FIELD]}")
                status, receipt = d12_result(proc.stdout, key, proc.returncode)
                statuses[key] = d12_known.verdict(key, status, receipt, known)
                row.update(status=status, receipt=receipt, verdict=statuses[key])
                d12_known.describe(key, status, receipt, statuses[key], known)
                continue
            exp, actual = parse_case(proc.stdout, key)
            if proc.returncode != 0 or exp != actual:
                raise ValueError(f"ordinary callback value mismatch or exit {proc.returncode}")
            statuses[key] = "observed"
        except (ValueError, OSError, sp.SubprocessError) as error:
            if not log.is_file():
                prefix = getattr(error, "output", None) or ""
                if isinstance(prefix, bytes):
                    prefix = prefix.decode(errors="replace")
                log.write_text(prefix + "\n" + str(error))
            statuses[key] = "error"
            print(f"{key}: {error}", file=sys.stderr)
    (out / "statuses.json").write_text(json.dumps({k: statuses[k] for k in cases()}, indent=2) + "\n")
    (out / "d12-callback-statuses.json").write_text(json.dumps({k: statuses[k] for k in sorted(D12_CALLBACKS)}, indent=2) + "\n")
    (out / "d12-audio-statuses.json").write_text(json.dumps({k: statuses[k] for k in sorted(d12_audio.ALL)}, indent=2) + "\n")
    (out / "d12-heap-abi-statuses.json").write_text(json.dumps({k: statuses[k] for k in sorted(d12_heap.CASES)}, indent=2) + "\n")
    (out / "d12-results.json").write_text(json.dumps(
        {"known_wrong_sha256": known_sha, "rows": d12_rows}, indent=2) + "\n")
    print(f"Ordinary callback/interface candidates: {sum(v == 'observed' for v in statuses.values())}/{len(statuses)}, "
          f"known wrong {sum(v == 'known-wrong' for v in statuses.values())}")
    negatives_ok = run_camera_negatives(binary, env, out)
    d12_negative_ok = dropped_event_control(binary, env, out)
    audio_ok=audio_control(binary,env,out)
    print(f"D12 controls: dropped event {'rejected' if d12_negative_ok else 'NOT REJECTED'}, "
          f"wrong duration {'rejected' if audio_ok else 'NOT REJECTED'}")
    return (any(s not in d12_known.ACCEPTED for s in statuses.values())
            or not negatives_ok or not d12_negative_ok or not audio_ok)


def audio_control(binary, env, out):
    key = "itf:libOpenSLES:SLPlay::GetDuration"
    name = "DISABLED_DigitalisOrdinaryCallback.SLPlay_GetDuration"
    try:
        job = sp.run([str(binary),"--gtest_color=no","--gtest_also_run_disabled_tests","--gtest_filter="+name],
                     cwd=binary.parent,env=dict(env,DIGITALIS_D12_BAD_DURATION="1"),
                     text=True,errors="replace",stdout=sp.PIPE,stderr=sp.STDOUT,timeout=30)
        (out/"d12-duration-mutant.txt").write_text(job.stdout)
        if job.returncode != 1 or not re.search(r"^\[\s*FAILED\s*\] "+re.escape(name)+r" \(",job.stdout,re.M):
            return False
        reference,observed=parse_vectors(job.stdout,key)
        for v,(e,a) in enumerate(zip(reference,observed)):
            if e[0]!=5 or e[4]!=2+v: return False
            want=e[:]; want[4]+=1
            if a!=want: return False
        return True
    except (ValueError, KeyError, OSError, sp.SubprocessError) as error:
        print(f"D12 duration control: {error}",file=sys.stderr)
        return False

def dropped_event_control(binary, env, out):
    key = "forward:libandroid:AChoreographer_postFrameCallback64"
    name = "DISABLED_DigitalisOrdinaryCallback.AChoreographer_postFrameCallback64"
    try:
        job = sp.run([str(binary), "--gtest_color=no", "--gtest_also_run_disabled_tests", "--gtest_filter=" + name],
                     cwd=binary.parent, env=dict(env, DIGITALIS_D12_DROP_EVENT="1"),
                     text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT, timeout=30)
        (out / "d12-missing-event.txt").write_text(job.stdout)
        if job.returncode != 1 or not re.search(r"^\[\s*FAILED\s*\] " + re.escape(name) + r" \(", job.stdout, re.M):
            return False
        reference, observed = parse_vectors(job.stdout, key)
        for ref, got in zip(reference, observed):
            # Length; then outer-call count + 3 args; then 11 guest callback
            # words and final return. Only the missing guest call may change.
            if ref[0] != 16 or ref[13] != 1 or ref[15] == 0:
                return False
            want = ref[:]
            want[5:16] = [0] * 11
            if got != want:
                return False
        return True
    except (ValueError, KeyError, OSError, sp.SubprocessError) as error:
        print(f"D12 dropped-event control: {error}", file=sys.stderr)
        return False


def d12_state(raw, key, row):
    """The state of a D12 case from its output and process exit. Only "observed" counts as tested."""
    if key == d12_camera.SHARED_KEY:
        d12_camera.shared_field(raw)
    status, _ = d12_result(raw, key, row.get("exit"))
    if row.get("status") != status or row.get("verdict") != status:
        raise ValueError(f"The stored D12 result differs from its raw output: {key}")
    return status


def receipts(directory, accepted):
    """One row for each accepted case. The others are measured, but do not count yet."""
    read_manifest(directory / "manifest.json")
    states = json.loads((directory / "statuses.json").read_text())
    if set(states) != selected() or any(v not in {"observed", "error"} for v in states.values()):
        raise ValueError("Missing or unknown ordinary callback status")
    d12_rows = json.loads((directory / "d12-results.json").read_text())["rows"]
    results = []
    for key, spec in attempt_cases().items():
        if key not in accepted:
            continue
        try:
            name = f"{spec['suite']}.{spec['test']}"
            raw = (directory / (name + ".txt")).read_text()
            expected, actual = parse_case(raw, key)
            state = d12_state(raw, key, d12_rows[key]) if key in D12_KEYS else states[key]
            results.append(dict(entry=key, status=state, expected=expected, actual=actual))
        except (ValueError, KeyError, OSError) as exc:
            results.append(dict(entry=key, status="error", expected=None, actual=None, diagnostic=str(exc)))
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
