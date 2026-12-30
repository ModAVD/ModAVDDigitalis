/*
 * Copyright (C) 2026 The Android Open Source Project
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

#ifndef BERBERIS_ANDROID_API_DIGITALIS_HOST_NATIVE_BRIDGE_H_
#define BERBERIS_ANDROID_API_DIGITALIS_HOST_NATIVE_BRIDGE_H_

namespace berberis {

// Makes `func`, the host's `symbol` of the library `soname`, callable for the guest if it is one of
// libnativebridge's queries. The guest then gets the answer of the host function itself.
// Returns false and does nothing for everything else.
bool WrapHostNativeBridgeQuery(const char* soname, const char* symbol, void* func);

}  // namespace berberis

#endif  // BERBERIS_ANDROID_API_DIGITALIS_HOST_NATIVE_BRIDGE_H_
