/*
 * Copyright (C) 2018 The Android Open Source Project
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

#include "berberis/kernel_api/exec_emulation.h"

#include <unistd.h>

#include <cstring>
#include <utility>

// region digitalis
#include <cstdint>

#include "berberis/base/copy_user.h"
// endregion
#include "berberis/base/mmap.h"
#include "berberis/base/strings.h"

namespace berberis {

namespace {

std::pair<const char*, size_t> GetGuestPlatformVarPrefixWithSize() {
  static constexpr char kGuestPlatformVarPrefix[] = "BERBERIS_GUEST_";
  return {kGuestPlatformVarPrefix, sizeof(kGuestPlatformVarPrefix) - 1};
}

bool IsPlatformVar(const char* s) {
  return StartsWith(s, "LD_CONFIG_FILE=") || StartsWith(s, "LD_LIBRARY_PATH=") ||
         StartsWith(s, "LD_DEBUG=") || StartsWith(s, "LD_PRELOAD=");
}

// region digitalis
// strlen for a string of the guest. Returns false and sets EFAULT if it cannot be read up to its
// end. Asks the kernel once for each page.
bool GuestStrlen(const char* str, size_t* size) {
  const size_t page_size = kPageSize;
  *size = 0;
  for (;;) {
    const char* start = str + *size;
    char byte;
    if (!CopyFromUser(&byte, start, sizeof(byte))) {
      return false;
    }
    const size_t rest_of_page = page_size - reinterpret_cast<uintptr_t>(start) % page_size;
    const size_t length = strnlen(start, rest_of_page);
    *size += length;
    if (length < rest_of_page) {
      return true;
    }
  }
}

// char* const* MangleGuestEnvp(ScopedMmap* dst, char* const* envp) {
//   if (envp == nullptr) {
//     return nullptr;
//   }
// Puts what execve has to get into *result. Returns false and sets EFAULT for a bad pointer.
bool MangleGuestEnvp(ScopedMmap* dst, char* const* envp, char* const** result) {
  *result = envp;
  if (envp == nullptr) {
    return true;
  }
  // endregion

  int env_count = 0;
  int text_size = 0;
  int mangle_count = 0;

  for (;; ++env_count) {
    // region digitalis
    // char* env = envp[env_count];
    char* env;
    if (!CopyFromUser(&env, &envp[env_count], sizeof(env))) {
      return false;
    }
    // endregion
    if (env == nullptr) {
      break;
    }

    // region digitalis
    size_t env_size;
    if (!GuestStrlen(env, &env_size)) {
      return false;
    }
    // endregion
    if (IsPlatformVar(env)) {
      ++mangle_count;
    }

    // region digitalis
    // text_size += strlen(env) + 1;  // count terminating '\0'
    text_size += env_size + 1;  // count terminating '\0'
    // endregion
  }

  if (mangle_count == 0) {
    // region digitalis
    // return envp;
    return true;
    // endregion
  }

  auto [guest_prefix, guest_prefix_size] = GetGuestPlatformVarPrefixWithSize();

  size_t array_size = sizeof(char*) * (env_count + 1);    // text pointers + terminating nullptr
  dst->Init(array_size + text_size +                      // array + orig text
            guest_prefix_size * mangle_count);            // added prefixes

  char** new_array = static_cast<char**>(dst->data());
  char* new_text = static_cast<char*>(dst->data()) + array_size;

  for (int i = 0; i < env_count; ++i) {
    char* env = envp[i];
    new_array[i] = new_text;

    if (IsPlatformVar(env)) {
      strcpy(new_text, guest_prefix);
      new_text += guest_prefix_size;
    }

    strcpy(new_text, env);
    new_text += strlen(env) + 1;  // count terminating '\0'
  }

  new_array[env_count] = nullptr;  // add terminating nullptr

  // region digitalis
  // return new_array;
  *result = new_array;
  return true;
  // endregion
}

}  // namespace

char** DemangleGuestEnvp(char** dst, char** envp) {
  auto [guest_prefix, guest_prefix_size] = GetGuestPlatformVarPrefixWithSize();

  for (; *envp; ++envp) {
    char* env = *envp;
    if (IsPlatformVar(env)) {
      continue;
    }
    if (StartsWith(env, guest_prefix) && IsPlatformVar(env + guest_prefix_size)) {
      env += guest_prefix_size;
    }
    *dst++ = env;
  }

  *dst++ = nullptr;
  return dst;
}

int ExecveForGuest(const char* filename, char* const argv[], char* const envp[]) {
  ScopedMmap new_envp;
  // region digitalis
  // return execve(filename, argv, MangleGuestEnvp(&new_envp, envp));
  char* const* host_envp;
  if (!MangleGuestEnvp(&new_envp, envp, &host_envp)) {
    return -1;
  }
  return execve(filename, argv, host_envp);
  // endregion
}

}  // namespace berberis
