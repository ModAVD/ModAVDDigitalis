#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Generate ordinary fake JVM tables for the real JNI trampolines, CI only.
The catalogue must agree with the installed repository source AND compile-time public
JNI signatures and slot offsets. All objects belong to the fixture."""
import argparse
import json
from pathlib import Path
import re
import sys
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import d12_env
import extra_forwards
from c9_receipts import add_test_module, write_sources, write_plan
SUITE = "DISABLED_DigitalisC9Jni"
VM = ["DestroyJavaVM", "AttachCurrentThread", "DetachCurrentThread", "GetEnv", "AttachCurrentThreadAsDaemon"]
HEADER = "digitalis_ci_c9_common.h"
SOURCE = "digitalis_ci_c9_jni_test.cc"
METHOD = re.compile(r"(?:NewObject|Call(?:Nonvirtual|Static)?(?:Object|Boolean|Byte|Char|Short|Int|Long|Float|Double|Void)Method)([VA]?)$")
RETURN_SHORTY = {"jobject":"L","jboolean":"Z","jbyte":"B","jchar":"C","jshort":"S","jint":"I",
                 "jlong":"J","jfloat":"F","jdouble":"D","void":"V"}
REGION = re.compile(r"(Get|Set)(Boolean|Byte|Char|Short|Int|Long|Float|Double)ArrayRegion$")
TYPES = {n:"j"+n.lower() for n in ("Boolean","Byte","Char","Short","Int","Long","Float","Double")}


def catalog():
    entries = []
    for line in (HERE/"c9-jni.tsv").read_text().splitlines():
        if line.startswith("#") or not line: continue
        name, result, params = line.split("\t")
        entries.append((name, result, params.split("|")))
    if len(entries)!=229 or len({e[0] for e in entries})!=229:
        raise ValueError("JNI table inventory changed")
    if any(p[0]!="JNIEnv *" for _,_,p in entries):
        raise ValueError("Bad public JNI receiver declaration")
    return entries


def cases():
    return d12_env.cases() | extra_forwards.cases() | {f"{kind}:{name}": {"test": f"{SUITE}.{kind}_{name}","vectors":2}
            for kind,names in (("jnienv",[r[0] for r in catalog()]),("javavm", VM))
            for name in names}


def verify_source(bt):
    source = json.loads((bt/"jni/api.json").read_text())
    # The independent Android17 JNI header uses const jvalue* for A forms;
    # the product API JSON omits const for those 31 pointer transports.
    # Check that precise, documented difference and no other mismatch.
    actual = [(x["name"], x["return_type"],
               ["const jvalue *" if t == "jvalue *" and METHOD.fullmatch(x["name"]) and x["name"].endswith("A")
                else t for t in x["param_types"]]) for x in source["functions"]]
    if source["interface"]!="JNIEnv" or actual!=catalog():
        raise ValueError("Exact JNI table names/order/types differ from test catalogue")
    jni = (bt/"jni/jni_trampolines.cc").read_text()
    if re.findall(r'"JavaVM::(\w+)"',jni)!=VM:
        raise ValueError("JavaVM actual registration inventory changed")


def typed(t): return t.strip()


def argument(t,i,name):
    if t=="const char *":
        if name in {"GetMethodID","GetStaticMethodID"}:
            return '(vector_id ? "normalMethod2" : "normalMethod")' if i==1 else '(vector_id ? "(J)J" : "(I)I")'
        if name in {"GetFieldID","GetStaticFieldID"}:
            return '(vector_id ? "normalField2" : "normalField")' if i==1 else '(vector_id ? "J" : "I")'
        if name in {"FindClass","DefineClass"}: return '(vector_id ? "c9/Fixture2" : "c9/Fixture")'
    if t=="jsize": return f"Count({i})"
    if t=="jboolean": return "static_cast<jboolean>(vector_id)"
    if t=="jint" and name.startswith("Release") and i>=2:
        return "(vector_id ? JNI_ABORT : 0)"
    if t=="jlong" and name=="NewDirectByteBuffer": return "static_cast<jlong>(32+vector_id*16)"
    if t=="jint" and name in {"PushLocalFrame","EnsureLocalCapacity"}: return f"static_cast<jint>(Count({i}))"
    return f"Argument<{typed(t)}>({i})"


def ret_expr(name,result):
    if name=="GetVersion": return "(vector_id ? JNI_VERSION_1_6 : JNI_VERSION_1_4)"
    if name in {"GetJavaVM","RegisterNatives"}: return "JNI_OK"
    return f"Result<{result}>()"


def declaration(params):
    return ", ".join(t if t=="..." else f"{typed(t)} a{i}" for i,t in enumerate(params))


def fake(name,result,params,idx):
    match = METHOD.fullmatch(name)
    args = [f"a{i}" for i,t in enumerate(params) if t!="..."]
    if match and match.group(1)=="A":
        fixed=", ".join(args[1:-1])
        body=f"return MethodTarget<{result}>({idx},a0,a{len(params)-1}, {fixed});"
    elif match:
        # Distinguishable wrong-slot targets. Never consume a host va_list
        # through a differently declared interface.
        body=f"return Ordinary<{result}>({idx}, {', '.join(args)});"
    elif name=="RegisterNatives":
        body=f"Begin({idx}, a0,a1,a2,a3); InvokeNative(a0,a2,a3); return JNI_OK;"
    elif name=="GetJavaVM":
        body=f"Begin({idx}, a0,a1!=nullptr); if(a1) *a1=&host_vm; return JNI_OK;"
    else:
        body=""
        if name=="FindClass":
            body+=f"""if(locale_probe) {{
  Append(extra_actual, {{{idx},Bits(a0),a1 && !std::strcmp(a1,"java/util/Locale")}});
  return locale_class;
}} """
        if name=="GetStaticMethodID":
            body+=f"""if(locale_probe) {{
  Append(extra_actual, {{{idx},Bits(a0),Bits(a1),a2 && !std::strcmp(a2,"setDefault"),
                        a3 && !std::strcmp(a3,"(Ljava/util/Locale;)V")}});
  return locale_mid;
}} """
        if name=="DeleteLocalRef":
            body+=f"""if(locale_probe) {{ Append(extra_actual, {{{idx},Bits(a0),Bits(a1)}}); return; }} """
        body+=f"Begin({idx}, {', '.join(args)}); "
        if any(t=="jboolean *" for t in params):
            i=params.index("jboolean *")
            body+=f"if(a{i}==copy_ptr) *a{i}=static_cast<jboolean>(vector_id); else ADD_FAILURE() << \"Wrong owned copy flag\"; "
        region=REGION.fullmatch(name)
        if region:
            t=TYPES[region.group(2)]
            body+=f"""if(a4==Argument<{params[4]}>(3) && a3==Count(2)) {{
  for(jsize j=0;j<a3;++j) {{
"""
            if region.group(1)=="Set":
                body+="    extra_actual.push_back(Semantic(a4[j]));\n"
            else:
                body+=f"    a4[j]=Argument<{t}>(10+j);\n"
            body+="  }\n} else ADD_FAILURE() << \"Wrong owned region arguments\"; "
        body+=f"return {ret_expr(name,result)};"
    return f"{result} F_{name}({declaration(params)}) {{\n  {body}\n}}\n"


def ordinary_test(name,result,params,idx,negative=False):
    key=f"jnienv:{name}" if not negative else "negative:JNI_wrong_slot"
    test=f"jnienv_{name}" if not negative else "negative_wrong_slot"
    actual_method="GetStaticIntField" if negative else name
    # Public receiver type is always the guest JNIEnv pointer; the fake
    # should observe precisely the independently selected host object.
    lines=[f"TEST({SUITE},{test}) {{", "  Init();", "  for (int v=0;v<2;++v) {", "    Reset(v);"]
    args=[]
    for i,t in enumerate(params[1:]):
        args.append(f"arg{i}")
        expr=argument(t,i,name)
        if name=="RegisterNatives":
            if i==1:
                lines+=["    native_pc=NativeRecorder();",
                        "    native_method={const_cast<char*>(kNativeName),const_cast<char*>(kNativeSignature),reinterpret_cast<void*>(native_pc)};"]
                expr="&native_method"
            elif i==2: expr="static_cast<jint>(1)"
        if name=="GetJavaVM" and i==0:
            lines.append("    JavaVM* output=nullptr;")
            expr="&output"
        lines.append(f"    auto arg{i}={expr};")
        if t=="jboolean *":
            lines+= [f"    copy_ptr=arg{i}; copy_output=true; *copy_ptr=static_cast<jboolean>(2);"]
    region=REGION.fullmatch(name)
    if region:
        t=TYPES[region.group(2)]
        if region.group(1)=="Set":
            lines.append(f"    for(jsize j=0;j<arg2;++j) const_cast<{t}*>(arg3)[j]=Argument<{t}>(10+j);")
        lines.append(f"    for(jsize j=0;j<arg2;++j) extra_expected.push_back(Semantic(Argument<{t}>(10+j)));")
    if name=="RegisterNatives":
        lines.append("    extra_expected=NativeExpected();")
    lines += ["    Frame frame; frame.Put(guest_env[v]);"]+[f"    frame.Put({a});" for a in args]
    expr=", ".join(args)
    if name=="GetJavaVM": expr="arg0!=nullptr"
    lines.append(f"    Words expected=Expect({idx}{', ' if expr else ''}{expr});")
    lines.append(f"    auto pc=Bits(guest_env[v]->functions->{actual_method});")
    lines.append("    const bool invoked=frame.Invoke(pc);")
    if name=="GetJavaVM":
        lines.append("    extra_expected.push_back(Bits(guest_vm)); extra_actual.push_back(Bits(output));")
    if region and region.group(1)=="Get":
        lines.append("    for(jsize j=0;j<arg2;++j) extra_actual.push_back(Semantic(arg3[j]));")
    lines+= [f"    extra_expected.push_back(Bits(&F_{name})); extra_actual.push_back(pc);",
            f"    Finish<{result}>(\"{key}\",frame,invoked,expected,{('0' if result=='void' else 'Bits('+ret_expr(name,result)+')')});",
            "  }", "}"]
    return "\n".join(lines)+"\n"


def method_test(name,result,params,mode,idx,slots):
    target=(name[:-1] if mode=="V" else name)+"A" if mode!="A" else name
    ret="V" if name.startswith("NewObject") else RETURN_SHORTY[result]
    fixed=params[1:-1]
    args=[f"arg{i}" for i in range(len(fixed))]
    lines=[f"TEST({SUITE},jnienv_{name}) {{","  Init();","  for(int v=0;v<2;++v) {","    Reset(v);",
           f"    MakeJavaArgs('{ret}',v);"]
    for i,t in enumerate(fixed):
        lines.append(f"    auto arg{i}=Argument<{typed(t)}>({i});")
        if t=="jmethodID":
            lines.append(f"    expected_mid=arg{i};")
    if name=="CallStaticVoidMethodV":
        lines+=["    locale_probe=true; locale_class=Argument<jclass>(21); locale_mid=Argument<jmethodID>(22);",
                f"    if(v==0) extra_expected={{{slots['FindClass']},Bits(&host_env[v]),1,"
                f"{slots['GetStaticMethodID']},Bits(&host_env[v]),Bits(locale_class),1,1,"
                f"{slots['DeleteLocalRef']},Bits(&host_env[v]),Bits(locale_class)}};"]
    lines+=["    Frame frame; frame.Put(guest_env[v]);"]+[f"    frame.Put({a});" for a in args]
    if mode=="A": lines.append("    direct_array=true; frame.Put(java_args.data());")
    elif mode=="V":
        lines.append(f"    VaFixture fixture({len(fixed)+1}); frame.Put(&fixture.va);")
    else:
        lines.append("    ForJava([&](auto arg) { frame.Put(Promote(arg)); },java_args.data());")
    lines+=[f"    Words expected=Expect({slots[target]}, {', '.join(args)});", "    expected.push_back(1);"]
    if mode=="A": lines.append("    expected.push_back(Bits(java_args.data()));")
    else: lines.append("    Append(extra_expected,{Bits(&host_env[v]),Bits(expected_mid)});")
    lines += ["    Append(expected,JavaWords(java_args.data()));",
              f"    auto pc=Bits(guest_env[v]->functions->{name});",
              "    const bool invoked=frame.Invoke(pc);",
              "    Append(extra_actual,shorty_observed);",
              f"    extra_expected.push_back(Bits(&F_{name})); extra_actual.push_back(pc);",
              f"    Finish<{result}>(\"jnienv:{name}\",frame,invoked,expected,"+
              ("0" if result=="void" else f"Bits(Result<{result}>())")+");",
              "  }","}"]
    return "\n".join(lines)+"\n"


def vm_test(name):
    idx=0x103+VM.index(name)
    func={"DestroyJavaVM":"VmDestroy","AttachCurrentThread":"VmAttach","DetachCurrentThread":"VmDetach",
          "GetEnv":"VmGetEnv","AttachCurrentThreadAsDaemon":"VmDaemon"}[name]
    lines=[f"TEST({SUITE},javavm_{name}) {{","  Init();","  for(int v=0;v<2;++v) {","    Reset(v);",
           "    Frame frame; frame.Put(guest_vm);",f"    Words expected{{{idx},Bits(&host_vm)}};"]
    if name in {"AttachCurrentThread","AttachCurrentThreadAsDaemon"}:
        lines+=["    JNIEnv* output=nullptr;",
                "    JavaVMAttachArgs args{v?JNI_VERSION_1_6:JNI_VERSION_1_4,Argument<char*>(1),Argument<jobject>(2)};",
                "    frame.Put(&output); frame.Put(&args);",
                "    Append(expected,{1,Bits(&args)});"]
    elif name=="GetEnv":
        lines+=["    void* output=nullptr; jint version=v?JNI_VERSION_1_6:JNI_VERSION_1_4;",
                "    frame.Put(&output); frame.Put(version); Append(expected,{1,Semantic(version)});"]
    lines+=[f"    auto pc=Bits(guest_vm->functions->{name});","    bool invoked=frame.Invoke(pc);"]
    if name in {"AttachCurrentThread","AttachCurrentThreadAsDaemon","GetEnv"}:
        lines+=["    extra_expected.push_back(Bits(guest_env[v])); extra_actual.push_back(Bits(output));"]
    lines+=[f"    extra_expected.push_back(Bits(&{func})); extra_actual.push_back(pc);",
            f"    Finish<jint>(\"javavm:{name}\",frame,invoked,expected,Bits(static_cast<jint>("+
            ("v?JNI_ERR:JNI_OK" if name in {"DestroyJavaVM","DetachCurrentThread"} else "JNI_OK")+")));",
            "  }",*(["  CheckJvmtiCallbacks();"] if name=="GetEnv" else []),"}"]
    return "\n".join(lines)+"\n"


def table_slots():
    return {name:i+4 for i,(name,_,_) in enumerate(catalog())}


def generated():
    entries=catalog()
    slots=table_slots()
    fakes=[]; table=[]; tests=[]
    for name,result,params in entries:
        idx=slots[name]
        fakes.append(fake(name,result,params,idx))
        # Type & slot declarations checked against the independently compiled
        # public Android JNI header, not just against the product JSON.
        fakes.append(f'static_assert(std::is_same_v<decltype(&F_{name}),decltype(table.{name})>);')
        fakes.append(f'static_assert(offsetof(JNINativeInterface,{name})=={idx}*sizeof(void*));')
        table.append(f"  table.{name}=&F_{name};")
        mode=METHOD.fullmatch(name)
        if mode: tests.append(method_test(name,result,params,mode.group(1),idx,slots))
        else: tests.append(ordinary_test(name,result,params,idx))
        if name=="GetIntField":
            tests.append(ordinary_test(name,result,params,idx,negative=True))
    for name in VM: tests.append(vm_test(name))
    for marker,part in (("// @FAKES@",fakes),("// @TABLE@",table),("// @TESTS@",tests)):
        if marker=="// @FAKES@":
            text=(HERE/"c9_jni_test.cc").read_text()
        if text.count(marker)!=1: raise ValueError(f"Missing generation anchor {marker}")
        text=text.replace(marker,"\n".join(part))
    return text


def fixture_sources(bt):
    """Produce the exact host fixture texts without editing product files."""
    verify_source(bt)
    # Compile the installed repository product source and original generated JNI
    # registration headers in a host-only test module. The local runtime
    # implements only ordinary fake method metadata and JNI host table.
    # Host glibc's public guest_loader header lacks the Android enum in the
    # original locale helper; a host-only compatibility declaration keeps its
    # body unmodified (our fixture never invokes real locale/loader operations).
    helper=(bt/"jni/guest_jni_trampolines.cc").read_text()
    helper='#include <memory>\n#if !defined(__BIONIC__)\nconstexpr uint64_t ANDROID_DLEXT_USE_NAMESPACE=0x200;\n#endif\n'+helper
    # Include cstdint before the ordinary host compatibility constant.
    helper='#include <cstdint>\n'+helper
    # The whole guest-loader library would bring the device/ELF loader
    # dependency chain into this owned fake-JVM host fixture (the current
    # host test binary does not link it). The four unused locale-helper
    # references have strict local failure-only definitions; never supply a
    # usable loader or return a pretend-success value.
    api=bt.parent/"native_bridge_support/android_api"
    added=d12_env.source(api)+"\n"+extra_forwards.source(api,table_slots())
    return {HEADER:(HERE/"c9_common.h").read_text(),SOURCE:generated().replace("// @D12@",added),
            **extra_forwards.tables(bt),
            "digitalis_ci_c9_jni_product.cc":(bt/"jni/jni_trampolines.cc").read_text(),
            "digitalis_ci_c9_jni_helper.cc":helper,
            "digitalis_ci_c9_jni_loader_guard.cc":(HERE/"c9_jni_loader_guard.cc").read_text()}


def prepare(top,out):
    # CI installs the checkout's src/binary_translation via component.py apply
    # before generation; this is its AOSP build location, not the fetched base.
    bt=top/"frameworks/libs/binary_translation"
    dst=bt/"android_api/digitalis_extra_proxy"
    files=fixture_sources(bt)
    hashes=write_sources(dst,files)
    bp=dst/"Android.bp"
    bp.write_text(add_test_module(bp.read_text(),[k for k in files if k.endswith(".cc")],
        headers=("jni_headers","libopenjdkjvmti_headers","libberberis_jni_headers",
                 "libberberis_guest_loader_headers","libberberis_guest_os_primitives_headers",
                 "libberberis_native_bridge_headers"),
        generated=("libberberis_jni_gen_headers","libberberis_jvmti_gen_headers",
                   "libberberis_jvmti_ext_gen_headers"),
        include_dirs=("frameworks/libs/binary_translation/jni",)))
    control={"negative:JNI_wrong_slot":{"test":f"{SUITE}.negative_wrong_slot","vectors":2}}
    control["negative:D12_env"]={"test":f"{SUITE}.env_wrong_receiver","vectors":2,"fault":"D12Env"}
    control.update(extra_forwards.CONTROLS)
    write_plan(out,cases(),control,hashes)
    print(f"JNI C9 catalogue: {len(cases())} keys, {2*len(cases())} ordinary vectors")


if __name__=="__main__":
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("top",type=Path); p.add_argument("manifest",type=Path)
    a=p.parse_args(); prepare(a.top,a.manifest)
