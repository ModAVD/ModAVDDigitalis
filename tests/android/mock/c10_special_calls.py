#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Isolated ordinary EGL/GLES custom and callback entry fixtures."""
import json
from pathlib import Path
import re
from dynamic_forwarding import source_prefix
from custom_forwarding import insert
HERE=Path(__file__).resolve().parent
CASES={
    "gx2":{
        "forward:libGLESv2:glDebugMessageCallbackKHR":"register_debug",
        "forward:libGLESv2:glGetPointervKHR":"query_debug",
    },
    "gx3":{
        "forward:libGLESv3:glDebugMessageCallbackKHR":"register_debug",
        "forward:libGLESv3:glGetPointervKHR":"query_debug",
    },
    "vkm":{
        "proc:vulkan:vkGetDeviceProcAddr":"device_proc",
        "proc:vulkan:vkGetInstanceProcAddr":"instance_proc",
        "proc:vulkan:vkEnumerateDeviceExtensionProperties":"device_enum",
        "proc:vulkan:vkEnumerateInstanceExtensionProperties":"instance_enum",
        "forward:libvulkan:vkBeginCommandBuffer":"begin_direct",
        "proc:vulkan:vkBeginCommandBuffer":"begin_proc",
    },
    "vkdebug":{
        "proc:vulkan:vkCreateDebugReportCallbackEXT":"report",
        "proc:vulkan:vkCreateDebugUtilsMessengerEXT":"utils",
    },
    "vkd":{"forward:libvulkan:vkCmdPushDescriptorSetWithTemplate2":"push_direct","proc:vulkan:vkCmdPushDescriptorSetWithTemplate2":"push_proc","proc:vulkan:vkCmdPushDescriptorSetWithTemplate2KHR":"push_khr","proc:vulkan:vkGetDescriptorEXT":"descriptor","proc:vulkan:vkGetPipelinePropertiesEXT":"pipeline_properties","proc:vulkan:vkGetDeviceFaultInfoEXT":"device_fault"},
    "vka":{"proc:vulkan:vkBuildAccelerationStructuresKHR":"host_build","proc:vulkan:vkCmdBuildAccelerationStructuresKHR":"command_build","proc:vulkan:vkCmdBuildAccelerationStructuresIndirectKHR":"indirect_build","proc:vulkan:vkGetAccelerationStructureBuildSizesKHR":"build_sizes"},
    "vko":{"proc:vulkan:vkGetAccelerationStructureOpaqueCaptureDescriptorDataEXT":"accelerationstructure","proc:vulkan:vkGetBufferOpaqueCaptureDescriptorDataEXT":"buffer","proc:vulkan:vkGetImageOpaqueCaptureDescriptorDataEXT":"image","proc:vulkan:vkGetImageViewOpaqueCaptureDescriptorDataEXT":"imageview","proc:vulkan:vkGetSamplerOpaqueCaptureDescriptorDataEXT":"sampler","proc:vulkan:vkGetTensorOpaqueCaptureDescriptorDataARM":"tensor","proc:vulkan:vkGetTensorViewOpaqueCaptureDescriptorDataARM":"tensorview","proc:vulkan:vkGetExternalComputeQueueDataNV":"queue_data","proc:vulkan:vkCmdCuLaunchKernelNVX":"cu_launch","proc:vulkan:vkCmdCudaLaunchKernelNV":"cuda_launch"},
    "vkandroid":{"forward:libvulkan:vkCreateAndroidSurfaceKHR":"surface_direct","proc:vulkan:vkCreateAndroidSurfaceKHR":"surface_proc","forward:libvulkan:vkGetAndroidHardwareBufferPropertiesANDROID":"properties_direct","proc:vulkan:vkGetAndroidHardwareBufferPropertiesANDROID":"properties_proc","forward:libvulkan:vkGetMemoryAndroidHardwareBufferANDROID":"memory_direct","proc:vulkan:vkGetMemoryAndroidHardwareBufferANDROID":"memory_proc"},
    "eglx":{
        "proc:egl:eglDebugMessageControlKHR":"debug_control",
        "proc:egl:glBlobCacheCallbacksANGLE":"blob_cache",
        "proc:egl:eglExportVkImageANGLE":"export_image",
        "proc:egl:eglGetNativeClientBufferANDROID":"native_buffer",
        "proc:egl:eglGetProcAddress":"proc_address",
    },
}
# Extra chains for entries that already are candidates. "<entry>#<what>" is a
# receipt of its own, so a failure here stays apart from the entry's normal
# values and can be recorded, or fixed, without touching them.
SCENARIOS={
    "vkunknown":{
        "proc:vulkan:vkCreateBuffer#unknown-node":"create",
        "proc:vulkan:vkCmdBindDescriptorBuffersEXT#unknown-node":"bind",
    },
    "vkahb":{
        "forward:libvulkan:vkAllocateMemory#android-chain":"memory",
        "forward:libvulkan:vkCreateImage#android-chain":"image",
        "forward:libvulkan:vkCreateSamplerYcbcrConversion#android-chain":"conversion",
    },
}
GROUPS=(*CASES,*SCENARIOS)
def names(group):
    return (CASES if group in CASES else SCENARIOS)[group]
def vectors(group,name):
    if name=="descriptor":return 20
    if group=="vka" or name.endswith(("_enum","_launch")):return 6
    return 4 if group=="vkahb" or name.startswith("surface_") else 2
def specs(group):
    return {k:{"test":"DISABLED_DigitalisC10"+group+"."+name,"vectors":vectors(group,name)}
            for k,name in names(group).items()}
def negatives(group):
    if group=="eglx":
        return {"negative:c10_blob_swap":{"test":"DISABLED_DigitalisC10eglx.negative_blob_swap",
                   "vectors":2,"fault":"callback-swap"}}
    if group=="vkunknown":
        return {"negative:c10_unknown_dropped":{"test":"DISABLED_DigitalisC10vkunknown.negative_dropped",
                   "vectors":2,"fault":"chain-node"}}
    if group=="vkahb":
        return {"negative:c10_android_buffer":{"test":"DISABLED_DigitalisC10vkahb.negative_buffer",
                   "vectors":4,"fault":"chain-field"}}
    return {}
def validate():
    keys=[key for cases in CASES.values() for key in cases]
    if len(keys)!=len(set(keys)):raise ValueError("Duplicate C10 custom entry")
    return set(keys)
def scenario_entries():
    """The candidate behind every scenario receipt."""
    keys=[key for cases in SCENARIOS.values() for key in cases]
    if len(keys)!=len(set(keys)) or any(not re.fullmatch(r"[A-Za-z0-9:]+#[a-z-]+",key) for key in keys):
        raise ValueError("Bad C10 scenario name")
    return {key.partition("#")[0] for key in keys}
def fixtures(bt,api,group):
    cc=insert((HERE/"remaining_callback_common.h").read_text(),"void OrdinaryReceipt(",
              "[[maybe_unused]] void OrdinaryReceipt(")
    files={
        "digitalis_ci_c9_common.h":(HERE/"c9_common.h").read_text(),
        "digitalis_ci_c9_proc_common.h":(HERE/"c9_proc_common.h").read_text(),
        "digitalis_ci_c10_common.h":(HERE/"c10_common.h").read_text(),
        "digitalis_ci_remaining_callback_common.h":cc,
    }
    if group in ("gx2","gx3"):
        lib="libGLESv2" if group=="gx2" else "libGLESv3"
        stem="gles2" if group=="gx2" else "gles3"
        table=(api/lib/"proxy/trampolines_arm64_to_x86_64-inl.h").read_text()
        for key in CASES[group]:
            n=key.rsplit(":",1)[1]
            if not re.search(r'\{"'+re.escape(n)+r'"\s*,\s*DoCustomTrampoline_'+re.escape(n)+r'\s*,',table):
                raise ValueError(f"Actual ordinary GLES KHR row changed: {n}")
        # Unlike EGL/Vulkan, these two library sources invoke a macro
        # rather than spelling InitProxyLibrary out. Keep the two real
        # callback/query wrappers above the architecture-table boundary
        # and leave the shipping registration out of this local fixture.
        raw=(api/lib/"proxy"/(stem+"_trampolines.cc")).read_text()
        anchor="#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM) && defined(__i386__)"
        init=f'DEFINE_INIT_PROXY_LIBRARY("{lib}.so")'
        if raw.count(anchor)!=1 or raw.count(init)!=1:
            raise ValueError(f"Unexpected ordinary GLES source layout: {lib}")
        gles=raw.split(anchor,1)[0].rstrip()
        if "DEFINE_INIT_PROXY_LIBRARY(" in gles:
            raise ValueError(f"Unexpected shipping GLES initialization: {lib}")
        gles+="\n}  // namespace\n}  // namespace berberis\n"
        source=insert((HERE/"c10_gles_special.cc").read_text(),"// @GLES_SOURCE@",gles)
        source=source.replace("@GROUP@",group).replace("@LIB@",lib)
        files["digitalis_ci_c10_gles_special.cc"]=source
    elif group=="eglx":
        table=(api/"libEGL/proxy/opengl_trampolines-inl.h").read_text()
        extra=(bt/"android_api/digitalis_extra_proxy/digitalis_extra_libegl_trampolines.cc").read_text()
        for name in ("eglGetNativeClientBufferANDROID","eglGetProcAddress"):
            if not re.search(r'\{"'+re.escape(name)+r'"\s*,\s*(?!nullptr)',table):
                raise ValueError(f"Actual ordinary EGL registration changed: {name}")
        for name in ("eglDebugMessageControlKHR","glBlobCacheCallbacksANGLE","eglExportVkImageANGLE"):
            if ('{"'+name+'",') not in extra:raise ValueError(f"Actual ANGLE registration changed: {name}")
        egl=source_prefix((api/"libEGL/proxy/egl_trampolines.cc").read_text(),
                           "}  // namespace\n}  // namespace berberis")
        egl=insert(egl,"HostCode WrapEglGuestFunction(","[[maybe_unused]] HostCode WrapEglGuestFunction(")
        extra=insert(extra,'REGISTER_DIGITALIS_EXTRA_TRAMPOLINE_OVERRIDES("libEGL.so", kDigitalisLibEGLOverrides)',
                     "// Test locally through the actual override row.")
        bridge=insert((HERE/"c9_egl_bridge.cc").read_text(),"// @UPSTREAM_EGL@",egl)
        bridge=insert(bridge,"// @EXTRA_EGL@",extra)
        # EGL-only group uses real dynamic lookups, no direct Vulkan binding.
        bridge+='\n#include "digitalis_ci_c10_common.h"\nnamespace berberis::c10 {\n'
        bridge+='GuestAddr Direct(const char*,uintptr_t){return 0;}\n}\n'
        files["digitalis_ci_c10_egl_special_bridge.cc"]=bridge
        files["digitalis_ci_c10_egl_special.cc"]=(HERE/"c10_egl_special.cc").read_text()
    elif group in ("vkm","vkdebug","vkd","vka","vko","vkandroid","vkunknown","vkahb"):
        # The group-level Vulkan bridge is built once by c10_prepare.
        if group=="vkunknown":
            # One root the product rebuilds, and one it forwards untouched.
            # A change here would make both cases test the same path.
            custom=json.loads((api/"libvulkan/proxy/custom_trampolines_arm64_to_x86_64.json").read_text())["symbols"]
            if "vkCreateBuffer" not in custom or "vkCmdBindDescriptorBuffersEXT" in custom:
                raise ValueError("The converted and the forwarded Vulkan chain roots changed")
        if group=="vkm":
            files["digitalis_ci_c10_vk_manual.cc"]=(HERE/"c10_vk_manual.cc").read_text()
        else:
            files["digitalis_ci_c10_complex_common.h"]=(HERE/"c10_complex_common.h").read_text()
            stem={"vkdebug":"debug","vkd":"descriptor","vka":"acceleration","vko":"opaque","vkandroid":"android","vkunknown":"unknown","vkahb":"ahb"}[group]
            files[f"digitalis_ci_c10_vk_{stem}.cc"]=(HERE/f"c10_vk_{stem}.cc").read_text()
    else:raise ValueError(group)
    return files
