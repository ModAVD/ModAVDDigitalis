/*
 * Copyright (C) 2024 The Android Open Source Project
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

#include <sys/stat.h>

#include "berberis/guest_state/guest_addr.h"

namespace berberis {

int ConvertHostStatToGuestArch(const struct stat& host_stat, GuestAddr guest_addr) {
  // Stat is compatible, just copy over.
  *ToHostAddr<struct stat>(guest_addr) = host_stat;
  return 0;
}

}  // namespace berberis
