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

#include "berberis/kernel_api/main_executable_real_path_emulation.h"

#include <fcntl.h>
#include <sys/stat.h>

#include "berberis/base/config_globals.h"
#include "berberis/base/scoped_errno.h"

namespace berberis {

const char* TryMatchMainExecutableLink(dev_t device, ino_t inode) {
  ScopedErrno scoped_errno;

  // /proc/self/exe and /proc/<pid>/exe are the same file, as /proc/self is a link to /proc/<pid>!
  // So we only need to check if /proc/self/exe and 'pathname' refer to the same (link) file.
  // The st_ino and st_dev fields taken together uniquely identify the file within the system.
  // Do not cache /proc/self/exe lstat to handle situations after fork/clone!
  struct stat exe_stat;
  const char* executable = GetMainExecutableRealPath();
  if (executable && lstat("/proc/self/exe", &exe_stat) == 0 && inode == exe_stat.st_ino &&
      device == exe_stat.st_dev) {
    return executable;
  }
  return nullptr;
}

const char* TryReadLinkToMainExecutableRealPath(int dirfd, const char* pathname, int flags) {
  ScopedErrno scoped_errno;
  struct stat cur_stat;
  if (!GetMainExecutableRealPath() ||
      fstatat(dirfd, pathname, &cur_stat, AT_SYMLINK_NOFOLLOW | flags) != 0 ||
      !S_ISLNK(cur_stat.st_mode)) {
    return nullptr;
  }
  return TryMatchMainExecutableLink(cur_stat.st_dev, cur_stat.st_ino);
}

}  // namespace berberis
