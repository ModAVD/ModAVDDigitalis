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

#ifndef BERBERIS_RUNTIME_PRIMITIVES_HOST_FUNCTION_WRAPPER_INSTALL_H_
#define BERBERIS_RUNTIME_PRIMITIVES_HOST_FUNCTION_WRAPPER_INSTALL_H_

#include "berberis/guest_state/guest_addr.h"

namespace berberis {

class MachineCode;

// Cold-time installation seam for guest-specific adaptors. The generator is
// invoked synchronously while the common wrapper installation lock is held;
// the context may therefore refer to the caller's stack.
void InstallTrampolineWithGenerator(GuestAddr pc,
                                    bool is_host_func,
                                    const char* name,
                                    void (*generate)(MachineCode*, const void*),
                                    const void* context);

}  // namespace berberis

#endif  // BERBERIS_RUNTIME_PRIMITIVES_HOST_FUNCTION_WRAPPER_INSTALL_H_
