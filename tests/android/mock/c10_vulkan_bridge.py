#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""One ordinary Vulkan bridge per disjoint C10 host compilation group."""
from pathlib import Path
import re
from dynamic_forwarding import source_prefix
from custom_forwarding import insert

HERE = Path(__file__).resolve().parent


def bridge_sources(bt, api, directs, extra_names):
    direct = sorted(set(directs))
    extra_names = set(extra_names)
    if not extra_names <= set(direct):
        raise ValueError("An extra fixture must be a named direct entry")
    table = (api/"libvulkan/proxy/trampolines_arm64_to_x86_64-inl.h").read_text()
    for name in direct:
        match = re.search(r'\{"'+re.escape(name)+r'"\s*,\s*([^,\n]+)', table)
        if not match or match[1].strip() != "DoCustomTrampolineWithThunk_"+name:
            raise ValueError(f"Actual ordinary direct Vulkan wrapper changed: {name}")
    vk = source_prefix((api/"libvulkan/proxy/vulkan_trampolines.cc").read_text(),
                       "}  // namespace berberis")
    vk = insert(vk, "std::mutex g_primary_command_buffer_mutex;",
                "[[maybe_unused]] std::mutex g_primary_command_buffer_mutex;")
    bridge = insert((HERE/"c9_vulkan_bridge.cc").read_text(), "// @UPSTREAM_VULKAN@", vk)
    files = {}
    if extra_names:
        # Keep the actual extra implementation in its OWN translation unit:
        # the generated primary Vulkan proxy has an anonymous namespace
        # with different typed PFN aliases. No shipping init is performed.
        extra = (bt/"android_api/digitalis_extra_proxy/digitalis_extra_libvulkan_trampolines.cc").read_text()
        for name in sorted(extra_names):
            if not re.search(r'\{"'+re.escape(name)+r'"\s*,\s*DoTrampoline_'+re.escape(name)+r'\s*,\s*nullptr\}',extra):
                raise ValueError(f"Actual ordinary extra row changed: {name}")
        extra = insert(extra,
            'REGISTER_DIGITALIS_EXTRA_TRAMPOLINE_OVERRIDES("libvulkan.so", kDigitalisLibVulkanOverrides)',
            "// The following fixture-only accessor reads the real table.")
        extra = insert(extra, "}  // namespace\n}  // namespace berberis",
            """}  // namespace
TrampolineFunc C10FindVulkanExtra(const char* name) {
  for (const auto& entry : kDigitalisLibVulkanOverrides) {
    if (std::strcmp(entry.name,name)==0) return entry.marshal_and_call;
  }
  return nullptr;
}
}  // namespace berberis""")
        files["digitalis_ci_c10_vulkan_extra.cc"]='#include <cstring>\n'+extra
    bridge += '\n#include "digitalis_ci_c10_common.h"\n'
    if extra_names:
        bridge += 'namespace berberis { TrampolineFunc C10FindVulkanExtra(const char*); }\n'
    bridge += 'namespace berberis::c10 {\nGuestAddr Direct(const char* name,uintptr_t target) {\n'
    for name in direct:
        if name in extra_names:
            bridge += (f'if(std::strcmp(name,"{name}")==0){{auto trampoline=C10FindVulkanExtra(name);'
                       'if(!trampoline)return 0;static ChainedTrampoline chain;'
                       f'chain={{DoCustomTrampolineWithThunk_{name},reinterpret_cast<void*>(target)}};'
                       'MakeTrampolineCallable(static_cast<GuestAddr>(target),false,trampoline,&chain,name);'
                       'return static_cast<GuestAddr>(target);}\n')
        else:
            # Call the exact actual registry wrapper with a local fake
            # target. Product table installation is independently covered
            # by the proxy-library builder unit tests.
            bridge += (f'if(std::strcmp(name,"{name}")==0){{WrapHostFunctionImpl(reinterpret_cast<void*>(target),'
                       f'DoCustomTrampolineWithThunk_{name},name);return static_cast<GuestAddr>(target);}}\n')
    bridge += '(void)name;(void)target;return 0;\n}\n}\n'
    files["digitalis_ci_c10_vulkan_bridge.cc"] = bridge
    return files

