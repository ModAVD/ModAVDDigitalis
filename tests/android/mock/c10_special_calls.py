#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Isolated ordinary EGL/GLES custom and callback entry fixtures."""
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
    "eglx":{
        "proc:egl:eglDebugMessageControlKHR":"debug_control",
        "proc:egl:glBlobCacheCallbacksANGLE":"blob_cache",
        "proc:egl:eglExportVkImageANGLE":"export_image",
        "proc:egl:eglGetNativeClientBufferANDROID":"native_buffer",
        "proc:egl:eglGetProcAddress":"proc_address",
    },
}
GROUPS=tuple(CASES)
def specs(group):
    return {k:{"test":"DISABLED_DigitalisC10"+group+"."+name,"vectors":6 if name.endswith("_enum") else 2}
            for k,name in CASES[group].items()}
def negatives(group):
    return {"negative:c10_blob_swap":{"test":"DISABLED_DigitalisC10eglx.negative_blob_swap",
               "vectors":2,"fault":"callback-swap"}} if group=="eglx" else {}
def validate():
    keys=[key for cases in CASES.values() for key in cases]
    if len(keys)!=len(set(keys)):raise ValueError("Duplicate C10 custom entry")
    return set(keys)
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
        gles=source_prefix((api/lib/"proxy"/(stem+"_trampolines.cc")).read_text(),
                           "}  // namespace\n}  // namespace berberis")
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
    elif group in ("vkm","vkdebug"):
        table=(api/"libvulkan/proxy/trampolines_arm64_to_x86_64-inl.h").read_text()
        vk=source_prefix((api/"libvulkan/proxy/vulkan_trampolines.cc").read_text(),"}  // namespace berberis")
        marker="std::mutex g_primary_command_buffer_mutex;"
        vk=insert(vk,marker,"[[maybe_unused]] "+marker)
        bridge=insert((HERE/"c9_vulkan_bridge.cc").read_text(),"// @UPSTREAM_VULKAN@",vk)
        bridge+='\n#include "digitalis_ci_c10_common.h"\nnamespace berberis::c10 {\n'
        bridge+='GuestAddr Direct(const char* name,uintptr_t target) {\n'
        if group=="vkm":
            for n in ("vkBeginCommandBuffer","vkAllocateCommandBuffers"):
                match=re.search(r'\{"'+re.escape(n)+r'"\s*,\s*([^,\n]+)',table)
                if not match or match[1].strip()!="DoCustomTrampolineWithThunk_"+n:
                    raise ValueError(f"Actual ordinary lifecycle row changed: {n}")
                bridge+=(f'if(std::strcmp(name,"{n}")==0){{WrapHostFunctionImpl(reinterpret_cast<void*>(target),'
                         f'DoCustomTrampolineWithThunk_{n},name);return static_cast<GuestAddr>(target);}}\n')
            files["digitalis_ci_c10_vk_manual.cc"]=(HERE/"c10_vk_manual.cc").read_text()
        else:
            files["digitalis_ci_c10_complex_common.h"]=(HERE/"c10_complex_common.h").read_text()
            files["digitalis_ci_c10_vk_debug.cc"]=(HERE/"c10_vk_debug.cc").read_text()
        bridge+='(void)name;(void)target;return 0;\n}\n}\n'
        files["digitalis_ci_c10_vk_special_bridge.cc"]=bridge
    else:raise ValueError(group)
    return files
