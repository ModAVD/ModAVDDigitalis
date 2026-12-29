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

#ifndef BERBERIS_CODE_GEN_LIB_GEN_ADAPTOR_H_
#define BERBERIS_CODE_GEN_LIB_GEN_ADAPTOR_H_

#include "berberis/assembler/machine_code.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/runtime_primitives/host_code.h"
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)
#include "berberis/runtime_primitives/host_function_wrapper_impl.h"
#endif

namespace berberis {

void GenTrampolineAdaptor(MachineCode* mc,
                          GuestAddr pc,
                          HostCode marshall,
                          const void* arg,
                          const char* name);

#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)
void GenDirectVoidTrampolineAdaptor(MachineCode* mc,
                                    GuestAddr pc,
                                    HostCode callee,
                                    const char* name,
                                    DirectVoidCallSpec spec);

void GenDirectReturn32TrampolineAdaptor(MachineCode* mc,
                                        GuestAddr pc,
                                        HostCode callee,
                                        const char* name,
                                        DirectReturn32CallSpec spec);

void GenDirectLibcTrampolineAdaptor(MachineCode* mc,
                                    GuestAddr pc,
                                    HostCode callee,
                                    const char* name,
                                    DirectLibcCallKind kind);
#endif

}  // namespace berberis

#endif  // BERBERIS_CODE_GEN_LIB_GEN_ADAPTOR_H_
