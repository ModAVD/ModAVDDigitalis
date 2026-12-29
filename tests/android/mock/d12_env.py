# SPDX-License-Identifier: Apache-2.0
"""Generate ordinary Android ABI tests against the selected ARM64 product binding."""
from pathlib import Path
import re
HERE = Path(__file__).parent
SUITE = "DISABLED_DigitalisC9Jni"
def catalog():
    rows = [s.split("\t") for s in (HERE/"d12-env.tsv").read_text().splitlines()]
    if len(rows) != 33 or len({r[1] for r in rows}) != 33: raise ValueError("D12 ABI catalog changed")
    return rows
def cases():
    return {f"forward:{lib}:{name}": {"test": f"{SUITE}.d12_{name}", "vectors": 2}
            for lib, name, _ in catalog()}
def inputs():
    return [Path(lib)/"proxy/trampolines_arm64_to_x86_64-inl.h" for lib in sorted({r[0] for r in catalog()})] + [
        Path("libnativehelper/proxy/nativehelper_trampolines.cc"),
        Path("libjnigraphics/proxy/libjnigraphics_trampolines.cc")]
def source(api):
    out = ["namespace d12 {", (HERE/"d12_custom.inc").read_text()]
    # Embed the actual selected entry and original custom bodies, never a new
    # stand-in conversion of guest to host JNIEnv. Keep the fixture types local.
    for i, (lib,name,binding) in enumerate(catalog(), 801):
        tab = (api/lib/"proxy/trampolines_arm64_to_x86_64-inl.h").read_text()
        target = "DoBadThunk" if binding.startswith("DoCustom") else "NULL"
        if tab.count(f'{{"{name}", {binding}, reinterpret_cast<void*>({target})}},') != 1:
            raise ValueError(f"{lib}:{name} selected ARM64 binding changed")
        if binding.startswith("DoCustom"):
            fil = "nativehelper_trampolines.cc" if lib=="libnativehelper" else "libjnigraphics_trampolines.cc"
            original = (api/lib/"proxy"/fil).read_text()
            matches = re.findall(r"^void "+re.escape(binding)+r"\([^{}]*\)\s*\{.*?^\}",original,re.M|re.S)
            if len(matches) != 1: raise ValueError("Missing or duplicate product body "+name)
            # Keep fake targets distinct from the real global declarations
            # in jni.h (including argument-dependent lookup).
            if name in {"JNI_CreateJavaVM","JNI_GetCreatedJavaVMs"}:
                out.extend([f"#define {name} D12_{name}",matches[0],f"#undef {name}"])
            else:
                out.append(matches[0])
            out.append(f'TEST({SUITE},d12_{name}) {{ Init(); for(int v=0;v<2;++v) {{ Reset(v); '
                       f'Check_{name}("forward:{lib}:{name}",v,{binding}); }} }}')
            continue
        m=re.fullmatch(r"GetTrampolineFunc<auto\(JNIEnv\*, (void\*(?:, void\*)*)\) -> (void\*|u?int32_t)>\(\)", binding)
        if not m: raise ValueError("Unexpected ordinary signature "+name)
        types=m[1].split(", "); ret=m[2]
        args=", ".join(f"{t} a{n}" for n,t in enumerate(types))
        # The host observation includes independent target identity and exact
        # converted receiver. All pointer arguments refer to owned objects.
        vals=", ".join(f"a{n}" for n in range(len(types)))
        out.append(f"{ret} fake_{name}(JNIEnv* env,{args}) {{ return Ordinary<{ret}>({i},env,{vals}); }}")
        def test(mutant):
            testname = "env_wrong_receiver" if mutant else "d12_"+name
            key = "negative:D12_env" if mutant else f"forward:{lib}:{name}"
            params=" ".join(f"auto a{n}=Argument<void*>({n}); frame.Put(a{n});" for n in range(len(types)))
            entry = "1-v" if mutant else "v"
            return f'''TEST({SUITE},{testname}) {{ Init();
  for(int v=0;v<2;++v) {{ Reset(v); Frame frame; frame.Put(guest_env[{entry}]); {params}
    {binding}.func(AsHostCode(&fake_{name}), &frame.state);
    Words e=Expect({i},{vals}); Words a=observed; e.push_back(1); a.push_back(calls);
    e.push_back(Bits(Result<{ret}>())); a.push_back(frame.Result<{ret}>());
    Receipt("{key}",v,e,a);
  }}
}}'''
        out.append(test(False))
        if name=="AAssetManager_fromJava": out.append(test(True))
    return "\n".join(out+["}  // namespace d12"])
