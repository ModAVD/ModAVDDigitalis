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

#include "berberis/kernel_api/open_emulation.h"

#include <fcntl.h>
#include <sys/stat.h>
// region digitalis
#include <sys/syscall.h>
// endregion
#include <unistd.h>

// region digitalis
#include <bit>
// endregion
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
// region digitalis
#include <string>
// endregion
#include <utility>

#include "berberis/base/arena_alloc.h"
#include "berberis/base/arena_map.h"
#include "berberis/base/arena_string.h"
#include "berberis/base/arena_vector.h"
#include "berberis/base/checks.h"
#include "berberis/base/fd.h"
#include "berberis/base/forever_alloc.h"
#include "berberis/base/tracing.h"
#include "berberis/guest_os_primitives/guest_map_shadow.h"
// region digitalis
#include "berberis/guest_os_primitives/interruptible_syscall.h"
#include "berberis/guest_os_primitives/scoped_pending_signals.h"
// endregion
#include "berberis/guest_state/guest_addr.h"
#include "berberis/kernel_api/main_executable_real_path_emulation.h"

namespace berberis {

namespace {

class EmulatedFileDescriptors {
 public:
  explicit EmulatedFileDescriptors() : fds_(&arena_) {}

  static EmulatedFileDescriptors* GetInstance() {
    static auto* g_emulated_proc_self_maps_fds = NewForever<EmulatedFileDescriptors>();
    return g_emulated_proc_self_maps_fds;
  }

  // Not copyable or movable.
  EmulatedFileDescriptors(const EmulatedFileDescriptors&) = delete;
  EmulatedFileDescriptors& operator=(const EmulatedFileDescriptors&) = delete;

  void Add(int fd) {
    std::lock_guard lock(mutex_);
    auto [unused_it, inserted] = fds_.insert(std::make_pair(fd, 0));
    if (!inserted) {
      // We expect every fd to be added at most once. But if it breaks let's consider it non-fatal.
      TRACE("Detected duplicated fd in EmulatedFileDescriptors");
    }
  }

  bool Contains(int fd) {
    std::lock_guard lock(mutex_);
    return fds_.find(fd) != fds_.end();
  }

  void Remove(int fd) {
    std::lock_guard lock(mutex_);
    auto it = fds_.find(fd);
    if (it != fds_.end()) {
      fds_.erase(it);
    }
  }

  // region digitalis
  void LockForFork() { mutex_.lock(); }
  void UnlockAfterFork() { mutex_.unlock(); }
  // endregion

 private:
  std::mutex mutex_;
  Arena arena_;
  // We use it as a set because we don't have ArenaSet, so client data isn't really used.
  ArenaMap<int, int> fds_;
};

// It's macro since we use it as string literal below.
#define PROC_SELF_MAPS "/proc/self/maps"

// Reader that works with custom allocator strings. Based on android::base::ReadFileToString.
template <typename String>
bool ReadProcSelfMapsToString(String& content) {
  int fd = open(PROC_SELF_MAPS, O_RDONLY);
  if (fd == -1) {
    return false;
  }
  char buf[4096] __attribute__((__uninitialized__));
  ssize_t n;
  while ((n = read(fd, &buf[0], sizeof(buf))) > 0) {
    content.append(buf, n);
  }
  close(fd);
  return n == 0;
}

// String split that works with custom allocator strings. Based on android::base::Split.
template <typename String>
ArenaVector<String> SplitLines(Arena* arena, const String& content) {
  ArenaVector<String> lines(arena);
  size_t base = 0;
  size_t found;
  while (true) {
    found = content.find_first_of('\n', base);
    lines.emplace_back(content, base, found - base, content.get_allocator());
    if (found == content.npos) break;
    base = found + 1;
  }
  return lines;
}

// Note that dirfd, flags and mode are only used to fallback to
// host's openat in case of failure.
// Avoid mallocs since bionic tests use it under malloc_disable (b/338211718).
int OpenatProcSelfMapsForGuest(int dirfd, int flags, mode_t mode) {
  TRACE("Openat for " PROC_SELF_MAPS);

  Arena arena;
  ArenaString file_data(&arena);
  bool success = ReadProcSelfMapsToString(file_data);
  if (!success) {
    TRACE("Cannot read " PROC_SELF_MAPS ", falling back to host's openat");
    return openat(dirfd, PROC_SELF_MAPS, flags, mode);
  }

  int mem_fd = CreateMemfdOrDie("[guest " PROC_SELF_MAPS "]");

  auto* maps_shadow = GuestMapShadow::GetInstance();

  auto lines = SplitLines(&arena, file_data);
  ArenaString guest_maps(&arena);
  for (size_t i = 0; i < lines.size(); i++) {
    uintptr_t start;
    uintptr_t end;
    int prot_offset;
    auto& cur_line = lines.at(i);
    if (sscanf(cur_line.c_str(), "%" SCNxPTR "-%" SCNxPTR " %n", &start, &end, &prot_offset) != 2) {
      if (!cur_line.empty()) {
        TRACE("Cannot parse " PROC_SELF_MAPS " line : %s", cur_line.c_str());
      }
      guest_maps.append(cur_line + "\n");
      continue;
    }
    // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
    // Give the guest a coherent ARM64 view of the dynamic linker. The process
    // has two linkers mapped: the guest ARM64 linker at
    // "/system/bin/arm64/linker64" (the real one for guest code, translated) and
    // the host x86_64 linker at "/apex/com.android.runtime/bin/linker64" (the
    // process's actual ELF interpreter). App introspection hard-codes the
    // canonical device linker paths — "/apex/com.android.runtime/bin/linker64",
    // "/system/bin/linker64" — and finds the linker's load base by matching one
    // of them in /proc/self/maps. On a real ARM64 device those paths ARE the
    // ARM64 linker; here they resolve to the HOST x86_64 linker, so an app that
    // pairs that host base with the ARM64 linker's symbol offset (which openat
    // redirection serves) reads host machine code as a guest pointer and
    // crashes (the MSA OAID SDK's soinfo-list anti-tamper walk did exactly this).
    // Rewrite the guest linker's path to the canonical location apps expect, and
    // drop the host linker's lines so introspection can't latch onto it.
    {
      static constexpr char kGuestArm64LinkerPath[] = "/system/bin/arm64/linker64";
      static constexpr char kCanonicalLinkerPath[] = "/apex/com.android.runtime/bin/linker64";
      size_t gpos = cur_line.find(kGuestArm64LinkerPath);
      if (gpos != ArenaString::npos) {
        cur_line.replace(gpos, sizeof(kGuestArm64LinkerPath) - 1, kCanonicalLinkerPath);
      } else if (cur_line.find(kCanonicalLinkerPath) != ArenaString::npos) {
        // Host x86_64 linker — hide it from the guest's view.
        continue;
      }
    }
#endif
    // endregion
    // Split the line into guest exec / no-exec chunks.
    uintptr_t original_start = start;
    while (start < end) {
      auto [is_exec, region_size] =
          maps_shadow->GetExecutableRegionSize(GuestAddr(start), end - start);
      // prot_offset points to "rwxp", so offset of "x" is 2 symbols away.
      cur_line.at(prot_offset + 2) = is_exec ? 'x' : '-';
      if ((start == original_start) && ((start + region_size) >= end)) {
        // Most often we should be able to just take the whole host line.
        guest_maps.append(cur_line);
        guest_maps.append("\n");
        break;
      }
      // We cannot print into cur_line in place since we don't want the terminating null. Also the
      // new range can theoretically be longer than the old one. E.g. if "a000-ba000" (len=10) is
      // split into "a000-aa000" (len=10) and "aa000-ba000" (len=11).
      // At max, for 64-bit pointers, we need 16(ptr)+1(-)+16(ptr)+1(\0)=34 symbols buffer,
      // so 64-bytes should be more than enough.
      char addr_range_buf[64];
      int chars_num = snprintf(addr_range_buf,
                               sizeof(addr_range_buf),
                               "%" PRIxPTR "-%" PRIxPTR,
                               start,
                               start + region_size);
      CHECK_LT(static_cast<size_t>(chars_num), sizeof(addr_range_buf));
      guest_maps.append(addr_range_buf);
      // Append the rest of the line starting from protections and including the front space.
      guest_maps.append(cur_line.data() + prot_offset - 1);
      guest_maps.append("\n");
      start += region_size;
    }
  }

  // Normally /proc/self/maps doesn't have newline at the end.
  // It's simpler to remove it than to not add it in the loop.
  CHECK_EQ(guest_maps.back(), '\n');
  guest_maps.pop_back();

  TRACE("--------\n%s\n--------", guest_maps.c_str());

  WriteFullyOrDie(mem_fd, guest_maps.c_str(), guest_maps.size());

  lseek(mem_fd, 0, 0);

  // region digitalis
  ScopedGuestSignalsDeferrer signals_deferrer;
  // endregion
  EmulatedFileDescriptors::GetInstance()->Add(mem_fd);

  return mem_fd;
}

bool IsProcSelfMaps(const struct stat& cur_stat) {
  struct stat proc_stat;
  // This check works for /proc/self/maps itself as well as symlinks. The caller has already
  // resolved the target for this lookup.
  return stat(PROC_SELF_MAPS, &proc_stat) == 0 && cur_stat.st_ino == proc_stat.st_ino &&
         cur_stat.st_dev == proc_stat.st_dev;
}

// In zygote this is not needed because native bridge is mounting
// /proc/cpuinfo to point to the emulated version. But for executables
// this does not happen and they end up reading host cpuinfo.
//
// Note that current selinux policies prevent us from mounting /proc/cpuinfo
// (replicating what zygote process does) for executables hence we need to
// emulate it here.
const char* TryTranslateProcCpuinfoPath(const char* path, const struct stat& cur_stat) {
#if defined(__ANDROID__)
  struct stat cpuinfo_stat;

  if (stat("/proc/cpuinfo", &cpuinfo_stat) == -1) {
    return nullptr;
  }

  if ((cur_stat.st_ino == cpuinfo_stat.st_ino) && (cur_stat.st_dev == cpuinfo_stat.st_dev)) {
    TRACE("openat: Translating %s to %s", path, kGuestCpuinfoPath);
    return kGuestCpuinfoPath;
  }
#else
  UNUSED(path, cur_stat);
#endif
  return nullptr;
}

// region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
// Serve a guest /proc/cpuinfo synthesized from the real online CPU count out of
// a memfd, instead of opening the static kGuestCpuinfoPath file. This keeps the
// guest-visible core count in sync with the actual emulator/host CPU config
// rather than a hard-coded value. Mirrors OpenatProcSelfMapsForGuest's
// synthesize-into-a-memfd approach.
int OpenatProcCpuinfoForGuest(int dirfd, int flags, mode_t mode) {
  long online = sysconf(_SC_NPROCESSORS_ONLN);
  std::string content = FormatGuestCpuinfo(online > 0 ? static_cast<int>(online) : 1);
  if (content.empty()) {
    // Unreachable in practice (FormatGuestCpuinfo always emits >=1 block); fall
    // back to the static file so behaviour degrades rather than breaks.
    return openat(dirfd, kGuestCpuinfoPath, flags, mode);
  }
  int mem_fd = CreateMemfdOrDie("[guest /proc/cpuinfo]");
  WriteFullyOrDie(mem_fd, content.c_str(), content.size());
  lseek(mem_fd, 0, 0);
  TRACE("Openat for /proc/cpuinfo: synthesized %zu bytes for %ld online cpu(s)",
        content.size(), online);
  return mem_fd;
}
#endif
// endregion

}  // namespace

bool IsFileDescriptorEmulatedProcSelfMaps(int fd) {
  // region digitalis
  ScopedGuestSignalsDeferrer signals_deferrer;
  // endregion
  return EmulatedFileDescriptors::GetInstance()->Contains(fd);
}

void CloseEmulatedProcSelfMapsFileDescriptor(int fd) {
  // region digitalis
  ScopedGuestSignalsDeferrer signals_deferrer;
  // endregion
  EmulatedFileDescriptors::GetInstance()->Remove(fd);
}

// region digitalis
void LockEmulatedFileDescriptorsForFork() {
  EmulatedFileDescriptors::GetInstance()->LockForFork();
}

void UnlockEmulatedFileDescriptorsAfterFork() {
  EmulatedFileDescriptors::GetInstance()->UnlockAfterFork();
}

#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
inline constexpr char kSystemArm64LibcxxPath[] = "/system/lib64/arm64/libc++.so";

// An app can ship the NDK's libc++.so, which is a GNU-ld linker script
// ("INPUT(-landroid_support -lc++_shared)"), not an ELF. The guest linker cannot
// parse it and aborts the dlopen ("too small to be an ELF executable"). Because
// the arm64 system library paths are flattened into the app namespace's search
// path with the app dir first (see native_bridge.cc CreateNamespace), this
// app-bundled script shadows the real /system/lib64/arm64/libc++.so — e.g.
// liblog.so (a transitive dependency of libmmkv.so) NEEDs libc++.so and resolves
// the broken script, crashing QQInput's TinkerSimpleApplication at startup. When
// the guest opens such a script, redirect to the real system libc++.so, which
// provides the same C++ runtime symbols.
const char* TryRedirectNdkLibcxxLinkerScript(int dirfd, const char* path) {
  if (path == nullptr) {
    return nullptr;
  }
  size_t len = strlen(path);
  static constexpr char kSuffix[] = "/libc++.so";
  constexpr size_t kSuffixLen = sizeof(kSuffix) - 1;
  if (len < kSuffixLen || strcmp(path + len - kSuffixLen, kSuffix) != 0) {
    return nullptr;
  }
  if (strcmp(path, kSystemArm64LibcxxPath) == 0) {
    return nullptr;  // already the real system copy
  }
  // Only look into a regular file. To open or read a FIFO or a device may take any time or change
  // it.
  struct stat file_stat;
  if (fstatat(dirfd, path, &file_stat, 0) != 0 || !S_ISREG(file_stat.st_mode)) {
    return nullptr;
  }
  int fd = openat(dirfd, path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) {
    return nullptr;
  }
  char magic[4] = {};
  ssize_t n = read(fd, magic, sizeof(magic));
  close(fd);
  // A directory cannot be read, and so few bytes are no linker script.
  if (n < static_cast<ssize_t>(sizeof(magic))) {
    return nullptr;
  }
  // A real ELF starts with 0x7f 'E' 'L' 'F' — leave those alone.
  if (magic[0] == 0x7f && magic[1] == 'E' && magic[2] == 'L' && magic[3] == 'F') {
    return nullptr;
  }
  // Non-ELF (the NDK GNU-ld linker script): redirect to the real system libc++.so.
  TRACE("openat: redirecting NDK libc++.so linker script \"%s\" to %s", path,
        kSystemArm64LibcxxPath);
  return kSystemArm64LibcxxPath;
}

inline constexpr char kGuestLinker64SelfPath[] = "/system/bin/linker64";
inline constexpr char kGuestLinker64RealPath[] = "/system/bin/arm64/linker64";

// The guest ARM64 dynamic linker sets its own realpath to the main executable's
// PT_INTERP string — "/system/bin/linker64" — and reports that as its name via
// dl_iterate_phdr. On the x86_64 host image that canonical path is a symlink to
// the HOST x86_64 linker (/apex/com.android.runtime/bin/linker64); the guest
// ARM64 linker actually lives at /system/bin/arm64/linker64. Guest code that
// resolves the linker's own non-exported internals by re-opening its reported
// path to read .symtab — ByteDance's xDL (used by ShadowHook and ByteHook), and
// any similar linker introspection — therefore opens a wrong-architecture ELF.
// It reads the section-header table from that x86_64 file at the *guest* linker's
// in-memory e_shoff, gets garbage, fails to locate .symtab, and cannot resolve
// symbols like soinfo::call_constructors — so ShadowHook aborts init with
// SHADOWHOOK_ERRNO_INIT_LINKER and native hooking is silently disabled. Redirect
// guest opens of the canonical linker path to the real ARM64 linker file so this
// introspection reads the correct ELF.
const char* TryRedirectGuestLinker64(const char* path) {
  if (path == nullptr || strcmp(path, kGuestLinker64SelfPath) != 0) {
    return nullptr;
  }
  TRACE("openat: redirecting guest linker \"%s\" to %s", path, kGuestLinker64RealPath);
  return kGuestLinker64RealPath;
}
#endif  // NATIVE_BRIDGE_GUEST_ARCH_ARM64
// endregion

// region digitalis
namespace {

// Opens the file with open_file, which has the arguments of openat(). Everything else here is
// quick.
template <typename OpenFile>
int OpenatForGuestWith(const OpenFile& open_file,
                       int dirfd,
                       const char* path,
                       int guest_flags,
                       mode_t mode) {
  // endregion
  int host_flags = ToHostOpenFlags(guest_flags);

  // The three procfs checks used to walk the same guest path independently.
  // Follow only a final link for the maps/cpuinfo identity checks. Keep the
  // link's own identity for /proc/self/exe and always perform the real open.
  struct stat link_stat;
  struct stat target_stat;
  const bool found = fstatat(dirfd, path, &link_stat, AT_SYMLINK_NOFOLLOW) == 0;
  // Let the kernel reject an unreadable or unterminated name before any
  // of the linker redirects below inspect it as a C string. Use the real
  // openat arguments so flag and descriptor errors retain their priority.
  if (!found && (errno == EFAULT || errno == ENAMETOOLONG)) {
    return openat(dirfd, path, host_flags, mode);
  }
  const bool link = found && S_ISLNK(link_stat.st_mode);
  // The kernel does not follow this link: it returns ELOOP or EEXIST, or opens the link itself
  // with O_PATH. Nothing behind the link matters then, and looking there would change the access
  // time of the link. Like the kernel, take O_CREAT | O_EXCL for O_NOFOLLOW.
  constexpr int kExclusive = O_CREAT | O_EXCL;
  if (link && ((host_flags & O_NOFOLLOW) != 0 || (host_flags & kExclusive) == kExclusive)) {
    return openat(dirfd, path, host_flags, mode);
  }
  // O_PATH opens a place in the file system and no contents, so there are none to emulate.
  const struct stat* target = nullptr;
  if (found && (host_flags & O_PATH) == 0) {
    if (!link) {
      target = &link_stat;
    } else if (fstatat(dirfd, path, &target_stat, 0) == 0) {
      target = &target_stat;
    }
  }
  if (target && IsProcSelfMaps(*target)) {
    return OpenatProcSelfMapsForGuest(dirfd, host_flags, mode);
  }

  const char* real_path = nullptr;
  if (link) {
    real_path = TryMatchMainExecutableLink(link_stat.st_dev, link_stat.st_ino);
  }

  if (target && real_path == nullptr) {
    real_path = TryTranslateProcCpuinfoPath(path, *target);
  }

  // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  // Only for reading: a program may also write its own copy, for example when it unpacks one.
  const bool read_only =
      (host_flags & O_ACCMODE) == O_RDONLY && (host_flags & (O_CREAT | O_TRUNC)) == 0;
  if (real_path == nullptr && read_only) {
    real_path = TryRedirectNdkLibcxxLinkerScript(dirfd, path);
  }
  if (real_path == nullptr) {
    real_path = TryRedirectGuestLinker64(path);
  }
#endif

#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  // For the arm64 guest, synthesize /proc/cpuinfo from the real online CPU
  // count instead of opening the static kGuestCpuinfoPath file. TryTranslate...
  // returns exactly that sentinel pointer when it matched /proc/cpuinfo.
  if (real_path == kGuestCpuinfoPath) {
    return OpenatProcCpuinfoForGuest(dirfd, host_flags, mode);
  }
#endif
  // endregion

  // region digitalis
  // return openat(dirfd, real_path != nullptr ? real_path : path, host_flags, mode);
  return open_file(dirfd, real_path != nullptr ? real_path : path, host_flags, mode);
}

}  // namespace

#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)
int OpenatForGuest(InterruptibleSyscall& syscall,
                   int dirfd,
                   const char* path,
                   int flags,
                   mode_t mode) {
  auto open_file = [&syscall](int dirfd, const char* path, int flags, mode_t mode) {
    return static_cast<int>(syscall(__NR_openat, dirfd, std::bit_cast<long>(path), flags, mode));
  };
  return OpenatForGuestWith(open_file, dirfd, path, flags, mode);
}
#endif

int OpenatForGuest(int dirfd, const char* path, int flags, mode_t mode) {
  auto open_file = [](int dirfd, const char* path, int flags, mode_t mode) {
    return openat(dirfd, path, flags, mode);
  };
  return OpenatForGuestWith(open_file, dirfd, path, flags, mode);
}
// endregion

int OpenForGuest(const char* path, int flags, mode_t mode) {
  return OpenatForGuest(AT_FDCWD, path, flags, mode);
}

}  // namespace berberis
