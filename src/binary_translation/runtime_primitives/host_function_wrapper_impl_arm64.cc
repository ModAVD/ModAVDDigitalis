/*
 * Copyright (C) 2023 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "berberis/runtime_primitives/host_function_wrapper_impl.h"

#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)
#include "berberis/code_gen_lib/gen_adaptor.h"

#include "host_function_wrapper_install.h"

namespace berberis {

void MakeDirectVoidTrampolineCallable(GuestAddr pc,
                                      bool is_host_func,
                                      HostCode func,
                                      const char* name,
                                      DirectVoidCallSpec spec) {
  // This TU belongs to libberberis_runtime_primitives_arm64, not the
  // guest-agnostic runtime archive. It can reference the ARM64-only emitter.
  struct Context {
    GuestAddr pc;
    HostCode func;
    const char* name;
    DirectVoidCallSpec spec;
  } context{pc, func, name, spec};
  InstallTrampolineWithGenerator(
      pc,
      is_host_func,
      name,
      [](MachineCode* mc, const void* opaque) {
        const auto& c = *static_cast<const Context*>(opaque);
        GenDirectVoidTrampolineAdaptor(mc, c.pc, c.func, c.name, c.spec);
      },
      &context);
}

void MakeDirectReturn32TrampolineCallable(GuestAddr pc,
                                          bool is_host_func,
                                          HostCode func,
                                          const char* name,
                                          DirectReturn32CallSpec spec) {
  struct Context {
    GuestAddr pc;
    HostCode func;
    const char* name;
    DirectReturn32CallSpec spec;
  } context{pc, func, name, spec};
  InstallTrampolineWithGenerator(
      pc,
      is_host_func,
      name,
      [](MachineCode* mc, const void* opaque) {
        const auto& c = *static_cast<const Context*>(opaque);
        GenDirectReturn32TrampolineAdaptor(mc, c.pc, c.func, c.name, c.spec);
      },
      &context);
}

void MakeDirectLibcTrampolineCallable(GuestAddr pc,
                                      bool is_host_func,
                                      HostCode func,
                                      const char* name,
                                      DirectLibcCallKind kind) {
  struct Context {
    GuestAddr pc;
    HostCode func;
    const char* name;
    DirectLibcCallKind kind;
  } context{pc, func, name, kind};
  InstallTrampolineWithGenerator(
      pc,
      is_host_func,
      name,
      [](MachineCode* mc, const void* opaque) {
        const auto& c = *static_cast<const Context*>(opaque);
        GenDirectLibcTrampolineAdaptor(mc, c.pc, c.func, c.name, c.kind);
      },
      &context);
}

}  // namespace berberis
#endif
