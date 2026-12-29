/*
 * Copyright (C) 2014 The Android Open Source Project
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

#ifndef BERBERIS_KERNEL_API_MAIN_EXECUTABLE_REAL_PATH_EMULATION_H_
#define BERBERIS_KERNEL_API_MAIN_EXECUTABLE_REAL_PATH_EMULATION_H_

#include <sys/types.h>

namespace berberis {

// A caller with the link's metadata need not walk its pathname again.
const char* TryMatchMainExecutableLink(dev_t device, ino_t inode);

// With AT_EMPTY_PATH in flags, an empty pathname stands for the link that dirfd itself refers to.
const char* TryReadLinkToMainExecutableRealPath(int dirfd, const char* pathname, int flags = 0);

}  // namespace berberis

#endif  // BERBERIS_KERNEL_API_MAIN_EXECUTABLE_REAL_PATH_EMULATION_H_
