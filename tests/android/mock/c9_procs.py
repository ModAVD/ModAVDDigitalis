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
from coverage import names, not_tested_rows
from c9_receipts import add_test_module, write_sources, write_plan
from dynamic_forwarding import source_prefix, verify_sources, VULKAN_GEN
from custom_forwarding import insert
GROUPS=("egl0","egl1","vulkan")
SCALAR={"void","void*","uint8_t","int8_t","uint16_t","int16_t","uint32_t","int32_t",
        "uint64_t","int64_t","float","double"}
# Android17 frameworks/native ae266dcb706d083868578cfedce381ef44488a07
# vulkan/include/vulkan/vk_android_native_buffer.h declares the four
# Android-native-buffer PFNs and VkSwapchainImageUsageFlagsANDROID as
# VkFlags. Include that actual header and assert all four signatures.
# Only this SC registry name lacks a regular Vulkan PFN in the Android17
# Vulkan-Headers include/vulkan/vulkan_core.h. Its independent XML
# signature uses already public VkPhysicalDevice, uint32_t and VkObjectType.
NO_CORE_PFN={"vkGetPhysicalDeviceRefreshableObjectTypesKHR"}

# The only named scalar/pointer constraints. Android17 Vulkan registry
# len/altlen metadata specifies these ordinary arrays/data buffers. The
# product generator printCustomTrampolies uses Length()/HostArrayHolder
# for a non-compatible pointer; vkFreeCommandBuffers also has a manual
# bounded command-buffer loop in vulkan_trampolines.cc. Keep these public
# length slots consistent with the owned cells even if the actual LP64
# conversion is a direct borrow. Do not constrain other scalar args.
# Byte/stride families below also keep count*stride within the owned
# buffer. glGetPointerv* use ordinary non-callback GL pointer query names
# (the actual custom wrapper distinguishes callback queries).
BOUNDED = {
    "glGetPointerv": {0: "PointerQuery"},
    "glGetPointervEXT": {0: "PointerQuery"},
    "glGetPointervKHR": {0: "PointerQuery"},
    "vkCmdBeginTransformFeedbackEXT": {2: "Count"},
    "vkCmdBindShadersEXT": {1: "Count"},
    "vkCmdBindTransformFeedbackBuffersEXT": {2: "Count"},
    "vkCmdBindVertexBuffers": {2: "Count"},
    "vkCmdBindVertexBuffers2": {2: "Count"},
    "vkCmdBindVertexBuffers2EXT": {2: "Count"},
    "vkCmdEndTransformFeedbackEXT": {2: "Count"},
    "vkCmdExecuteCommands": {1: "Count"},
    "vkCmdPushConstants": {4: "Bytes"},
    "vkCmdSetColorBlendEnableEXT": {2: "Count"},
    "vkCmdSetColorWriteEnableEXT": {1: "Count"},
    "vkCmdSetColorWriteMaskEXT": {2: "Count"},
    "vkCmdSetCoverageModulationTableNV": {1: "Count"},
    "vkCmdSetDescriptorBufferOffsetsEXT": {4: "Count"},
    "vkCmdSetSampleMaskEXT": {1: "SampleCount"},
    "vkCmdUpdateBuffer": {3: "Bytes"},
    "vkCmdWriteAccelerationStructuresPropertiesKHR": {1: "Count"},
    "vkCmdWriteAccelerationStructuresPropertiesNV": {1: "Count"},
    "vkCmdWriteMicromapsPropertiesEXT": {1: "Count"},
    "vkEnumeratePhysicalDevices": {1: "PointerCount"},
    "vkFreeCommandBuffers": {2: "Count"},
    "vkFreeDescriptorSets": {2: "Count"},
    "vkGetAccelerationStructureHandleNV": {2: "Bytes"},
    "vkGetDisplayPlaneSupportedDisplaysKHR": {2: "PointerCount"},
    "vkGetPhysicalDeviceCalibrateableTimeDomainsEXT": {1: "PointerCount"},
    "vkGetPhysicalDeviceCalibrateableTimeDomainsKHR": {1: "PointerCount"},
    "vkGetPhysicalDeviceRefreshableObjectTypesKHR": {1: "PointerCount"},
    "vkGetPhysicalDeviceSurfacePresentModesKHR": {2: "PointerCount"},
    "vkGetPipelineCacheData": {2: "PointerBytes"},
    "vkGetQueryPoolResults": {3: "SmallCount", 4: "Bytes", 6: "Stride"},
    "vkGetRayTracingCaptureReplayShaderGroupHandlesKHR": {3: "SmallCount", 4: "Bytes"},
    "vkGetRayTracingShaderGroupHandlesKHR": {3: "SmallCount", 4: "Bytes"},
    "vkGetRayTracingShaderGroupHandlesNV": {3: "SmallCount", 4: "Bytes"},
    "vkGetShaderBinaryDataEXT": {2: "PointerBytes"},
    "vkGetShaderInfoAMD": {4: "PointerBytes"},
    "vkGetSwapchainImagesKHR": {2: "PointerCount"},
    "vkGetValidationCacheDataEXT": {2: "PointerBytes"},
    "vkMergePipelineCaches": {2: "Count"},
    "vkMergeValidationCachesEXT": {2: "Count"},
    "vkQueueSignalReleaseImageANDROID": {1: "Count"},
    "vkWriteAccelerationStructuresPropertiesKHR": {1: "SmallCount", 4: "Bytes", 6: "Stride"},
    "vkWriteMicromapsPropertiesEXT": {1: "SmallCount", 4: "Bytes", 6: "Stride"},
}
BOOL_RESULTS={"GLboolean","EGLBoolean","VkBool32"}
SWAP_CASES={
    "egl0":("glColor4i",(0,3)),
    "egl1":("glUniform4i",(1,4)),
    "vulkan":("vkCmdDrawIndexed",(2,5)),
}
INT_TYPES={"uint8_t","int8_t","uint16_t","int16_t","uint32_t","int32_t",
           "uint64_t","int64_t","VkDeviceSize"}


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
    # Procedures are excluded one by one, never by a prefix rule.
    excluded={rule for rule,_,_ in not_tested_rows((HERE.parent/"not-tested.tsv").read_text(),"not-tested")}
    if set(rows)!=({k for k in required_pending|old_checked|excluded if k.startswith("proc:")}-
                   {k for k in old_checked if k.startswith("proc:") and k not in rows}):
        raise ValueError("Current pending/checked/not-tested proc names differ from the C9 inventory")
    # No unnamed global clamping: every exception must be an ordinary
    # named row with the exact typed slot in the independent catalogue.
    ordinary={row["name"]:row for row in rows.values() if row["category"]=="ordinary"}
    if set(BOUNDED)-ordinary.keys():
        raise ValueError(f"Unknown bounded ordinary signatures: {sorted(set(BOUNDED)-ordinary.keys())}")
    for name,rules in BOUNDED.items():
        args=ordinary[name]["args"]
        if any(not 0<=slot<len(args) or (rule.startswith("Pointer") and rule!="PointerQuery")!=("*" in args[slot])
               for slot,rule in rules.items()):
            raise ValueError(f"Incorrect public length slot type: {name}")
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


def bounded_rules(row):
    return BOUNDED.get(row["name"],{})


def boolean_return(row):
    return row["public"].split("|")[0] in BOOL_RESULTS


def width_control_candidate(row):
    # This is solely selection of a width negative GTest, not a policy
    # limiting the full-width argument generator. Every unbounded scalar
    # argument now uses the independent wide/narrow value oracle.
    if row["entry"].startswith("proc:egl:"):
        return (any(t in ("int64_t","uint64_t") and i not in bounded_rules(row)
                    for i,t in enumerate(row["args"])) and
                row["name"].startswith("eglClientWaitSync"))
    return row["name"] in {"vkCmdDispatchIndirect","vkCmdDrawIndirect","vkCmdDrawIndexedIndirect"}


def control_rows(group,rows=None):
    if rows is None: rows=group_rows(group)
    probe=next(row for row in rows if row["args"] and len(row["args"])>=2)
    width=next(row for row in rows if width_control_candidate(row))
    swap_name,slots=SWAP_CASES[group]
    swap=next(row for row in rows if row["name"]==swap_name)
    i,j=slots
    if (i==j or not 0<=i<len(swap["args"]) or not 0<=j<len(swap["args"])
            or swap["args"][i]!=swap["args"][j] or swap["args"][i] not in INT_TYPES
            or i in bounded_rules(swap) or j in bounded_rules(swap)):
        raise ValueError("Swap control requires two distinct ordinary same-type integer slots")
    return [("Identity",probe,9001,(-1,-1)),("DropArg",probe,9002,(-1,-1)),
            ("ExtraArg",probe,9003,(-1,-1)),("Width",width,9004,(-1,-1)),
            ("SwapIntegers",swap,9005,slots)]


def negative_specs(group,controls=None):
    if controls is None: controls=control_rows(group)
    suite="DISABLED_DigitalisC9"+group.capitalize()
    specs={}
    for fault,_,_,slots in controls:
        spec={"test":f"{suite}.negative_{fault}","vectors":2,"lookup":True,"fault":fault}
        if fault=="SwapIntegers": spec["slots"]=list(slots)
        specs[f"negative:{group}_{fault}"]=spec
    return specs


def register_options(row,swap=(-1,-1)):
    rules=",".join("{"+str(slot)+",ArgumentRule::"+rule+"}"
                   for slot,rule in sorted(bounded_rules(row).items()))
    bool_result="true" if boolean_return(row) else "false"
    return f"Rules({{{rules}}}),{bool_result},{swap[0]},{swap[1]}"


def emit(group,rows,ids,controls):
    suite="DISABLED_DigitalisC9"+group.capitalize()
    head=['#include "digitalis_ci_c9_proc_common.h"']
    is_vk=group=="vulkan"
    if is_vk:
        head += ["#include <hardware/hwvulkan.h>", "#include <vulkan/vulkan.h>",
                 "#include <vulkan/vk_android_native_buffer.h>"]
    head += ["namespace berberis::c9::proc { namespace {"]
    out=head
    for row in rows:
        ident=ids[row["entry"]]
        alias=f"Sig_{ident}"
        out += [f"using {alias}={fnsig(row)};"]
        if is_vk and row["name"] not in NO_CORE_PFN:
            out.append(f"static_assert(std::is_same_v<{alias},::PFN_{row['name']}>);")
        options=register_options(row)
        out.append(f'[[maybe_unused]] const auto r{ident}=Register<{alias},{ident}>("{suite}","{row["name"]}",'
                   f'"{row["entry"]}","{row["name"]}",Route::{route(row)},{options},__FILE__,__LINE__);')
    for fault,row,ident,slots in controls:
        alias=f"NegSig_{ident}"
        name="negative_"+fault
        key=f"negative:{group}_{fault}"
        options=register_options(row,slots)
        out += [f"using {alias}={fnsig(row)};",
                f'[[maybe_unused]] const auto n{ident}=Register<{alias},{ident},Fault::{fault}>('
                f'"{suite}","{name}","{key}","{row["name"]}",Route::{route(row)},{options},__FILE__,__LINE__);']
    return "\n".join(out+["} }",""])


def fixture_sources(bt,api,group):
    """Produce all exact bridge and test-chunk texts without editing files."""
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
        # Unlike EGL, Vulkan has already closed its anonymous namespace
        # at the architecture-selection anchor. Close only berberis here.
        vk=source_prefix((api/"libvulkan/proxy/vulkan_trampolines.cc").read_text(),"}  // namespace berberis")
        marker="std::mutex g_primary_command_buffer_mutex;"
        vk=insert(vk,marker,"[[maybe_unused]] "+marker)
        files["digitalis_ci_c9_vk_bridge.cc"]=insert((HERE/"c9_vulkan_bridge.cc").read_text(),"// @UPSTREAM_VULKAN@",vk)
    rows=group_rows(group)
    ids={key:100+i for i,key in enumerate(sorted(catalog()))}
    # Each control uses an actual ordinary lookup and owned fake target.
    controls=control_rows(group,rows)
    for n,start in enumerate(range(0,len(rows),96)):
        chunk=rows[start:start+96]
        files[f"digitalis_ci_c9_proc_{n}.cc"]=emit(group,chunk,ids,controls if n==0 else [])
    return files,controls


def prepare(top,out,group):
    # CI has already installed both checkout source trees at these AOSP
    # build locations (component.py apply); read the installed product files.
    bt=top/"frameworks/libs/binary_translation"
    api=top/"frameworks/libs/native_bridge_support/android_api"
    is_vk=group=="vulkan"
    dst=bt/"android_api/digitalis_extra_proxy"
    files,controls=fixture_sources(bt,api,group)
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
    negative=negative_specs(group,controls)
    categories=collections.Counter((row["entry"].split(":")[1],row["category"]) for row in catalog().values())
    plan=cases(group)
    write_plan(out,plan,negative,hashes,classification={":".join(k):v for k,v in sorted(categories.items())})
    print(f"C9 {group}: {len(plan)} named ordinary procedure candidates; no real GPU operations.")


if __name__=="__main__":
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("top",type=Path);p.add_argument("manifest",type=Path);p.add_argument("group",choices=GROUPS)
    a=p.parse_args();prepare(a.top,a.manifest,a.group)

