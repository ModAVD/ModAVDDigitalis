#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""CI-only ordinary EGL/GLES and Vulkan procedure-address fixture generation.
The independent registry catalog covers every previously pending name.
No service, actual GPU, complex structure, callback or pNext conversion."""
import argparse
import collections
from pathlib import Path
import re
import sys
HERE=Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent))
sys.path.insert(0,str(HERE))
from coverage import names
from c9_receipts import add_test_module, write_sources, write_plan
from dynamic_forwarding import source_prefix, verify_sources, VULKAN_GEN
from custom_forwarding import insert
GROUPS=("egl0","egl1","vulkan")
SCALAR={"void","void*","uint8_t","int8_t","uint16_t","int16_t","uint32_t","int32_t",
        "uint64_t","int64_t","float","double"}
# Four Android hardware-private header extensions and one Vulkan SC registry
# name have public XML signatures but no core PFN typedef. We construct the
# exact XML signature; actual lookup still decides if they are supported.
NO_CORE_PFN={"vkAcquireImageANDROID","vkQueueSignalReleaseImageANDROID",
             "vkGetSwapchainGrallocUsageANDROID","vkGetSwapchainGrallocUsage2ANDROID",
             "vkGetPhysicalDeviceRefreshableObjectTypesKHR"}


def catalog():
    rows={}
    for line in (HERE/"c9-procs.tsv").read_text().splitlines():
        if line.startswith("#") or not line: continue
        key,cls,route,result,args,registry,public=line.split("\t")
        if key in rows or not re.fullmatch(r"proc:(?:egl|vulkan):[A-Za-z0-9_]+",key):
            raise ValueError(f"Bad or duplicate procedure catalogue key: {key}")
        row={"entry":key,"name":key.rsplit(":",1)[1],"category":cls,"route":route,
             "result":result,"args":args.split("|") if args else [],"registry":registry,"public":public}
        if cls=="ordinary" and key.startswith("proc:egl:"):
            if result not in SCALAR or set(row["args"])-SCALAR or "void" in row["args"]:
                raise ValueError(f"Non-scalar ordinary EGL ABI: {key}")
        if cls=="ordinary" and key.startswith("proc:vulkan:"):
            if not result or "" in row["args"] or not all(re.fullmatch(r"[a-zA-Z0-9_* \[\]]+",t) for t in [result]+row["args"]):
                raise ValueError(f"Non-ordinary Vulkan declaration: {key}")
        if cls=="ordinary" and not registry:
            raise ValueError(f"Missing independent public declaration: {key}")
        rows[key]=row
    counts=collections.Counter(k.split(":")[1] for k in rows)
    if counts!={"egl":3453,"vulkan":749}:
        raise ValueError(f"Wrong pending C9 dynamic inventory: {counts}")
    # Next source revisions may add keys. They must be separately recorded,
    # never omitted or silently treated as a supported result.
    required_pending=names((HERE.parent/"not-yet-tested.txt").read_text(),"pending")
    old_checked=names((HERE.parent/"checked.txt").read_text(),"checked")
    if set(rows)!=({k for k in required_pending|old_checked if k.startswith("proc:")}- 
                   {k for k in old_checked if k.startswith("proc:") and k not in rows}):
        raise ValueError("Current pending/checked proc names differ from the C9 inventory")
    return rows


def group_rows(group):
    all_rows=catalog()
    egl=[row for key,row in sorted(all_rows.items()) if key.startswith("proc:egl:") and row["category"]=="ordinary"]
    vk=[row for key,row in sorted(all_rows.items()) if key.startswith("proc:vulkan:") and row["category"]=="ordinary"]
    # Deterministic disjoint alternating groups; compilation jobs can run
    # independently and share no artifact/receipt directory.
    if group=="egl0": return egl[::2]
    if group=="egl1": return egl[1::2]
    if group=="vulkan": return vk
    raise ValueError(group)


def cases(group):
    suite="DISABLED_DigitalisC9"+group.capitalize()
    return {r["entry"]:{"test":suite+"."+r["name"],"vectors":2,"lookup":True}
            for r in group_rows(group)}


def verify_registry_sources(api,bt):
    text=(api/"libEGL/proxy/opengl_trampolines-inl.h").read_text()
    core={name for name,thunk in re.findall(r'^\s*\{\s*"([^"]+)"\s*,\s*([^,\n]+)',text,re.M)
          if thunk.strip()!="nullptr"}
    extra_source=(bt/"android_api/digitalis_extra_proxy/digitalis_extra_libegl_trampolines.cc").read_text()
    extra_part=extra_source.split("kAngleProcs[] = {",1)[1].split("};",1)[0]
    extra=set(re.findall(r'\{\s*"([^"]+)"\s*,',extra_part))
    for key,row in catalog().items():
        if key.startswith("proc:egl:") and row["category"]=="ordinary":
            expected="egl-core" if row["name"] in core else "egl-angle" if row["name"] in extra else None
            if row["route"]!=expected:
                raise ValueError(f"Actual EGL lookup registration changed: {key}")
    return extra_source


def fnsig(row):
    return f"{row['result']} (*)({', '.join(row['args'])})"


def route(row):
    r=row["route"]
    if r=="egl-core": return "EglCore"
    if r=="egl-angle": return "EglAngle"
    if r=="device": return "Device"
    if r=="instance":
        if not row["args"] or row["args"][0] not in {"VkInstance","VkPhysicalDevice"}:
            return "Global"
        return "Instance"
    raise ValueError(f"Missing real lookup route for {row['entry']}")


def wide_argument(row):
    # Safe named ordinary wide-value families, never provide oversized
    # pointer-array lengths. All other scalar arguments have bounded values.
    if row["entry"].startswith("proc:egl:"):
        return (any(t in ("int64_t","uint64_t") for t in row["args"]) and
                row["name"].startswith(("glUniformHandle","glProgramUniformHandle","glVertexAttribL",
                                        "eglClientWaitSync","glWaitSync")))
    return row["name"] in {"vkCmdDrawIndirect","vkCmdDrawIndexedIndirect","vkCmdDispatchIndirect"}


def emit(group,rows,ids,controls):
    suite="DISABLED_DigitalisC9"+group.capitalize()
    head=['#include "digitalis_ci_c9_proc_common.h"']
    is_vk=group=="vulkan"
    if is_vk: head += ["#include <hardware/hwvulkan.h>","#include <vulkan/vulkan.h>"]
    head += ["namespace berberis::c9::proc { namespace {"]
    out=head
    for row in rows:
        ident=ids[row["entry"]]
        alias=f"Sig_{ident}"
        out += [f"using {alias}={fnsig(row)};"]
        if is_vk and row["name"] not in NO_CORE_PFN:
            out.append(f"static_assert(std::is_same_v<{alias},::PFN_{row['name']}>);")
        wide="true" if wide_argument(row) else "false"
        out.append(f'[[maybe_unused]] const auto r{ident}=Register<{alias},{ident}>("{suite}","{row["name"]}",'
                   f'"{row["entry"]}","{row["name"]}",Route::{route(row)},{wide},__FILE__,__LINE__);')
    for fault,row,ident in controls:
        alias=f"NegSig_{ident}"
        name="negative_"+fault
        key=f"negative:{group}_{fault}"
        wide="true" if fault=="Width" else ("true" if wide_argument(row) else "false")
        out += [f"using {alias}={fnsig(row)};",
                f'[[maybe_unused]] const auto n{ident}=Register<{alias},{ident},Fault::{fault}>('
                f'"{suite}","{name}","{key}","{row["name"]}",Route::{route(row)},{wide},__FILE__,__LINE__);']
    return "\n".join(out+["} }",""])


def prepare(top,out,group):
    bt=top/"frameworks/libs/binary_translation"
    api=top/"frameworks/libs/native_bridge_support/android_api"
    extra=verify_registry_sources(api,bt)
    verify_sources(api,bt) # preserve original exact lookup source anchors
    is_vk=group=="vulkan"
    files={"digitalis_ci_c9_common.h":(HERE/"c9_common.h").read_text(),
           "digitalis_ci_c9_proc_common.h":(HERE/"c9_proc_common.h").read_text()}
    if not is_vk:
        egl=source_prefix((api/"libEGL/proxy/egl_trampolines.cc").read_text(),"}  // namespace\n}  // namespace berberis")
        egl=insert(egl,"HostCode WrapEglGuestFunction(","[[maybe_unused]] HostCode WrapEglGuestFunction(")
        extra=insert(extra,'REGISTER_DIGITALIS_EXTRA_TRAMPOLINE_OVERRIDES("libEGL.so", kDigitalisLibEGLOverrides)',
                     "// Test locally through the actual override row.")
        bridge=insert((HERE/"c9_egl_bridge.cc").read_text(),"// @UPSTREAM_EGL@",egl)
        bridge=insert(bridge,"// @EXTRA_EGL@",extra)
        files["digitalis_ci_c9_egl_bridge.cc"]=bridge
    else:
        vk=source_prefix((api/"libvulkan/proxy/vulkan_trampolines.cc").read_text(),"}  // namespace\n}  // namespace berberis")
        marker="std::mutex g_primary_command_buffer_mutex;"
        vk=insert(vk,marker,"[[maybe_unused]] "+marker)
        files["digitalis_ci_c9_vk_bridge.cc"]=insert((HERE/"c9_vulkan_bridge.cc").read_text(),"// @UPSTREAM_VULKAN@",vk)
    rows=group_rows(group)
    ids={key:100+i for i,key in enumerate(sorted(catalog()))}
    # Each control uses an ordinary actual lookup and owned fake target.
    # Choose the width control only on a known ordinary wide family.
    probe=next(row for row in rows if row["args"] and len(row["args"])>=2)
    width=next(row for row in rows if wide_argument(row))
    controls=[("Identity",probe,9001),("DropArg",probe,9002),("ExtraArg",probe,9003),("Width",width,9004)]
    for n,start in enumerate(range(0,len(rows),96)):
        chunk=rows[start:start+96]
        files[f"digitalis_ci_c9_proc_{n}.cc"]=emit(group,chunk,ids,controls if n==0 else [])
    dst=bt/"android_api/digitalis_extra_proxy"
    hashes=write_sources(dst,files)
    bp=dst/"Android.bp"
    bp.write_text(add_test_module(bp.read_text(),[k for k in files if k.endswith(".cc")],
        headers=("hwvulkan_headers","vulkan_headers","libberberis_guest_loader_headers",
                 "libberberis_guest_os_primitives_headers"),
        generated=(VULKAN_GEN,) if is_vk else (),
        include_dirs=("frameworks/libs/native_bridge_support/android_api/libvulkan/proxy",
                      "frameworks/libs/native_bridge_support/android_api/libEGL/proxy",
                      "frameworks/libs/native_bridge_support/android_api/libEGL/proxy/include",
                      "frameworks/native/opengl/include"),
        cflags=("-DVK_USE_PLATFORM_ANDROID_KHR",)))
    suite="DISABLED_DigitalisC9"+group.capitalize()
    negative={f"negative:{group}_{fault}":{"test":f"{suite}.negative_{fault}","vectors":2,
                                         "lookup":True,"fault":fault}
              for fault,_,_ in controls}
    categories=collections.Counter((row["entry"].split(":")[1],row["category"]) for row in catalog().values())
    write_plan(out,cases(group),negative,hashes,classification={":".join(k):v for k,v in sorted(categories.items())})
    print(f"C9 {group}: {len(rows)} named ordinary procedure candidates; no real GPU operations.")


if __name__=="__main__":
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("top",type=Path);p.add_argument("manifest",type=Path);p.add_argument("group",choices=GROUPS)
    a=p.parse_args();prepare(a.top,a.manifest,a.group)
