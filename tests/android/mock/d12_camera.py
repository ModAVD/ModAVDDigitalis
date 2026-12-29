# SPDX-License-Identifier: Apache-2.0
"""Ordinary, initialized capture/session fields only. Never call unknown addresses."""
import json
import re
from custom_forwarding import one
from coverage import TABLE, array, cpp_text

CAP = "ACameraCaptureSession_captureCallbacks"
LOGICAL = "ACameraCaptureSession_logicalCamera_captureCallbacks"
STATE = "ACameraCaptureSession_stateCallbacks"
DEVICE = "ACameraDevice_StateCallbacks"
NAMES = {
    "ACameraCaptureSession_" + prefix + name + suffix:
        (LOGICAL if prefix else CAP) + suffix
    for prefix in ("", "logicalCamera_")
    for name in ("capture", "setRepeatingRequest") for suffix in ("", "V2")
}
NAMES.update({"ACameraDevice_createCaptureSession": STATE,
              "ACameraDevice_createCaptureSessionWithSessionParameters": STATE,
              "ACameraManager_openCamera": DEVICE, "ACameraManager_openSharedCamera": DEVICE})
KEYS = {"forward:libcamera2ndk:" + n for n in NAMES}
# The one public field that the translator's device conversion never fills. It
# exists for shared camera clients only. What reaches the host is recorded, not
# judged: the exact values of openSharedCamera do not include it.
SHARED_FIELD = "onClientSharedAccessPriorityChanged"
SHARED_KEY = "forward:libcamera2ndk:ACameraManager_openSharedCamera"
SRC = "digitalis_ci_d12_camera.cc"


def scalar(abi, ty):
    d = abi["types"][ty]
    if ty == "void":
        return "void"
    if d["kind"] == "pointer" and d["size"] == 64:
        return "void*"
    if d["kind"] == "int" and d["size"] in (8, 16, 32, 64):
        return ("int" if d["signed"] else "uint") + str(d["size"]) + "_t"
    raise ValueError(f"Unexpected published camera callback scalar: {ty}")


def layout(abi, name):
    decl = abi["types"]["struct " + name]
    fields = decl["fields"]
    expected = (["context","onDisconnected","onError","onClientSharedAccessPriorityChanged"] if name == DEVICE else
                ["context","onClosed","onReady","onActive"] if name == STATE else
                ["context","onCaptureStarted","onCaptureProgressed",
                 "onLogicalCameraCaptureCompleted" if name.startswith(LOGICAL) else "onCaptureCompleted",
                 "onLogicalCameraCaptureFailed" if name.startswith(LOGICAL) else "onCaptureFailed",
                 "onCaptureSequenceCompleted","onCaptureSequenceAborted","onCaptureBufferLost"])
    if ([f["name"] for f in fields] != expected or decl["size"] != 64 * len(fields)
            or [f["offset"] for f in fields] != [64*i for i in range(len(fields))]
            or scalar(abi, fields[0]["type"]) != "void*"):
        raise ValueError(f"Unexpected camera ABI: {name}")
    result = {}
    for f in fields[1:]:
        p = abi["types"][f["type"]]
        sig = abi["types"][p["pointee_type"]]
        args = [scalar(abi,t) for t in sig["params"]]
        if (p["kind"] != "pointer" or p["size"] != 64 or sig["kind"] != "function"
                or sig["return_type"] != "void" or args[0] != "void*" or len(args)>8):
            raise ValueError(f"Unexpected camera field shape: {name}.{f['name']}")
        result[f["name"]] = args
    return result


def shared_field(raw):
    """What the fake host got in the field that only shared clients use."""
    name = SHARED_KEY.rsplit(":", 1)[1]
    seen = [line.split("\t")[1:] for line in raw.splitlines() if line.startswith("D12_FIELD\t")]
    states = [row[3] for row in seen if len(row) == 4 and row[:2] == [name, SHARED_FIELD]]
    if len(seen) != 2 or [row[2] for row in seen if len(row) == 4] != ["0", "1"] or len(states) != 2:
        raise ValueError(f"Missing observation of {SHARED_FIELD}")
    if len(set(states)) != 1 or states[0] not in {"empty", "wrapped"}:
        raise ValueError(f"{SHARED_FIELD} reached the host with an unknown value: {states}")
    return states[0]


def source(api, overrides):
    lib = "libcamera2ndk"
    root = api / lib / "proxy"
    abi = json.loads((root / "api_arm64.json").read_text())
    text = (root / "android_camera_trampolines.cc").read_text()
    table = array(cpp_text(api / lib / TABLE), "KnownTrampoline", "kKnownTrampolines")
    out = ['#include "digitalis_ci_remaining_callback_common.h"', "namespace berberis { namespace {",
           "using camera_status_t = uint32_t;", "struct ACameraCaptureSession; struct ACaptureRequest;",
           "struct ACameraDevice; struct ACameraManager; struct ACaptureSessionOutputContainer;",
           "CallbackWords camera_exp, camera_got; unsigned stage, null_calls;"]
    groups = {}
    shared_args = None
    for group in sorted(set(NAMES.values())):
        groups[group] = layout(abi, group)
        out.append(f"struct {group} {{ void* context;")
        for field, args in groups[group].items():
            out.append(f"  void (*{field})({', '.join(args)}) = nullptr;")
        out.append("};")
        if group==DEVICE:
            shared_args = groups[group].pop(SHARED_FIELD)
        helper = one(rf"^{group}\*\s+ToHost{group}\([^{{}}]*\)\s*\{{.*?^\}}",
                     text, "actual " + group + " helper")
        out.append(helper)
    for k,(name,group) in enumerate(NAMES.items()):
        if name in overrides.get(lib,set()):
            raise ValueError(f"Unexpected camera binding override: {name}")
        thunk = "DoThunk_" + name
        body = one(rf"^camera_status_t {thunk}\([^{{}}]*\)\s*\{{.*?^\}}",text,thunk)
        sig = body.split("{",1)[0].strip()
        decl = sig[sig.index("(")+1:sig.rindex(")")].split(",")
        arg_names = [re.search(r"(\w+)\s*$", arg)[1] for arg in decl]
        types = [arg[:arg.rfind(arg_name)].strip() for arg,arg_name in zip(decl,arg_names)]
        cb_i = next(i for i,t in enumerate(types) if group in t)
        cb = arg_names[cb_i]
        binding = one(rf'^\s*\{{"{name}",\s*(GetTrampolineFunc<.*>\(\)),\s*reinterpret_cast<void\*>\({thunk}\)\}},',
                      table,name+" primary+thunk registration",re.M)
        fields = groups[group]
        # All input arrays and output pointers have properly typed local storage, not
        # merely integer addresses that a mock happens not to dereference.
        owned, setup, host_checks, post = {}, [], [], []
        for i,(ty,n) in enumerate(zip(types,arg_names)):
            if ty == "ACaptureRequest**":
                setup += ["ACaptureRequest* request=CallbackValue<ACaptureRequest*>(45);"]
                owned[i] = "&request"
                host_checks += [f"EXPECT_EQ({n}[0],CallbackValue<ACaptureRequest*>(45));"]
            elif ty == "int" and n == "numRequests":
                owned[i] = "1"
                host_checks += [f"EXPECT_EQ({n},1);"]
            elif ty in ("ACameraDevice**","ACameraCaptureSession**"):
                setup += [f"{ty[:-1]} output_{i}=nullptr;"]
                owned[i] = f"&output_{i}"
                host_checks += [f"*{n}=CallbackValue<{ty[:-1]}>(46);"]
                post += [f"EXPECT_EQ(output_{i},CallbackValue<{ty[:-1]}>(46));"]
            elif ty == "int*" or ty == "bool*":
                setup += [f"{ty[:-1]} output_{i}={{}};"]
                owned[i]=f"&output_{i}"
                want = "(cb_vector!=0)" if ty=="bool*" else "(431+cb_vector)"
                host_checks += [f"*{n}={want};"]
                post += [f"EXPECT_EQ(output_{i},{want});"]
            elif ty == "const char*":
                owned[i] = '(v?"d12-camera-B":"d12-camera-A")'
        out += [f"{group} raw_{name}{{}};", sig.replace(thunk,name)+" {",
                "  ++cb_outer_calls;",
                "  cb_outer_observed = {" + ",".join("0" if i==cb_i else "CallbackWord("+a+")"
                                                       for i,a in enumerate(arg_names))+"};",
                f"  if (stage == 2) {{ EXPECT_EQ({cb},nullptr); ++null_calls; return 73; }}",
                f"  if (!{cb} || {cb}->context != cb_records[0]) {{ ADD_FAILURE(); return 0; }}"]
        out.extend("  "+line for line in host_checks)
        shared = name == "ACameraManager_openSharedCamera"
        if shared:
            # Only a pointer comparison. An unexpected address is never called.
            out += [f"  if (stage == 1) {{ EXPECT_EQ({cb}->{SHARED_FIELD},nullptr); }} else {{",
                    f"    auto wrapped = WrapGuestFunction(GuestType(raw_{name}.{SHARED_FIELD}), \"d12-{SHARED_FIELD}\");",
                    f"    const char* seen = !{cb}->{SHARED_FIELD} ? \"empty\" : {cb}->{SHARED_FIELD} == wrapped ? \"wrapped\" : \"other\";",
                    f"    std::printf(\"D12_FIELD\\t{name}\\t{SHARED_FIELD}\\t%d\\t%s\\n\", cb_vector, seen);",
                    "  }"]
        for j,(f,args) in enumerate(fields.items()):
            num = 0x3200 + k*16 + j
            out += [f"  if (stage == 1) {{ EXPECT_EQ({cb}->{f},nullptr); }} else {{",
                    f"    auto expected_host = WrapGuestFunction(GuestType(raw_{name}.{f}), \"d12-{name}-{f}\");",
                    f"    if (!expected_host || !{cb}->{f} || expected_host != {cb}->{f}) {{ ADD_FAILURE(); return 0; }}",
                    "    *cb_records[0] = {};",
                    f"    FireOrdinaryCallback<0>({cb}->{f}, 0, {cb}->context);",
                    "    CallbackWords expected_words, actual_words;",
                    f"    AppendExpectedCallback<0, void, {', '.join(args)}>(expected_words,0,{num});",
                    "    AppendActualCallback(actual_words,0); EXPECT_EQ(expected_words,actual_words);",
                    "    camera_exp.push_back(expected_words.back()); camera_got.push_back(actual_words.back());",
                    "  }"]
        out += ["  if (stage == 1) { ++null_calls; } return 73;", "}", body,
                f"TEST_F(DISABLED_DigitalisOrdinaryCallback, {name}) {{",
                "  for (int v=0; v<2; ++v) {",
                "    stage=0; null_calls=0; ResetOrdinaryCallbacks(v); camera_exp.clear(); camera_got.clear();",
                "    ASSERT_NE(NewCallbackRecord<void>(0),nullptr);",
                f"    {group} guest{{}}; guest.context=cb_records[0];"]
        for j,(f,args) in enumerate(fields.items()):
            num = 0x3200+k*16+j
            out.append(f"    guest.{f}=reinterpret_cast<decltype(guest.{f})>(MakeOrdinaryRecorder<0,void,{', '.join(args)}>({num}));")
        if shared:
            out.append(f"    guest.{SHARED_FIELD}=reinterpret_cast<decltype(guest.{SHARED_FIELD})>("
                       f"MakeOrdinaryRecorder<0,void,{', '.join(shared_args)}>({0x3200+k*16+15}));")
        out += [f"    raw_{name}=guest;", f"    const auto binding={binding};",
                *("    "+s for s in setup),
                "    auto call=[&](auto* ptr) { ThreadState state{};"]
        expected = []
        for i,t in enumerate(types):
            value = ("ToGuestAddr(ptr)" if i==cb_i else f"CallbackWord({owned[i]})" if i in owned
                     else f"CallbackWord(CallbackValue<{t}>({i}))")
            out.append(f"      state.cpu.x[{i}]={value};")
            expected.append("0" if i==cb_i else value)
        out += [f"      binding.func(AsHostCode({thunk}),&state); return state.cpu.x[0]; }};",
                "    const auto rc=call(&guest);", *("    "+s for s in post), f"    CallbackWords e{{1,{','.join(expected)}}};",
                "    CallbackWords a{cb_outer_calls}; a.insert(a.end(),cb_outer_observed.begin(),cb_outer_observed.end());",
                "    e.insert(e.end(),camera_exp.begin(),camera_exp.end()); a.insert(a.end(),camera_got.begin(),camera_got.end());",
                f"    ASSERT_EQ(camera_exp.size(),{len(fields)}u); e.push_back(73); a.push_back(rc);",
                f'    OrdinaryReceipt("forward:libcamera2ndk:{name}",e,a);',
                f"    stage=1; {group} empty{{}}; empty.context=cb_records[0]; EXPECT_EQ(call(&empty),73u);",
                f"    stage=2; EXPECT_EQ(call(static_cast<{group}*>(nullptr)),73u); ASSERT_EQ(null_calls,2u);",
                f'    if (v==1) std::puts("D12_NULL {name} 1");', "  }", "}"]
    return "\n".join(out+["} }",""])
