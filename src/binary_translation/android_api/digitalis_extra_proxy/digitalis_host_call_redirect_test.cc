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

#include "gtest/gtest.h"

#if defined(__x86_64__)

#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>

#include "android-base/file.h"
#include "berberis/guest_abi/guest_call.h"
#include "berberis/guest_loader/guest_loader.h"
#include "berberis/guest_os_primitives/guest_map_shadow.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/runtime/berberis.h"

namespace berberis {

// There are no guest libraries in these tests. Weak, as other tests in the same program may need
// definitions of their own.
__attribute__((weak)) GuestLoader* GuestLoader::GetInstance() {
  return nullptr;
}
__attribute__((weak)) void* GuestLoader::DlOpen(const char*, int) {
  return nullptr;
}
__attribute__((weak)) GuestAddr GuestLoader::DlSym(void*, const char*) {
  return 0;
}

namespace {

// The test runs in a process of its own, where a failure is told by the exit code.
#define REQUIRE(condition)                                                \
  do {                                                                    \
    if (!(condition)) {                                                   \
      fprintf(stderr, "%s:%d: not %s\n", __FILE__, __LINE__, #condition); \
      _exit(1);                                                           \
    }                                                                     \
  } while (0)

uint64_t g_num_calls;

struct HookedLibrary {
  const char* name;
  char* code;  // Where to put the next guest function.
  int num_hooks = 0;
};

// Does to a library what app protection does to libartbase.so of ART: puts guest functions into its
// GOT, which count the call and go on with the function that was there. Here it is all functions
// from libc.
int HookLibcFunctions(dl_phdr_info* info, size_t, void* arg) {
  auto* library = static_cast<HookedLibrary*>(arg);
  if (info->dlpi_name == nullptr || strstr(info->dlpi_name, library->name) == nullptr) {
    return 0;
  }
  const Elf64_Dyn* dynamic = nullptr;
  for (int i = 0; i < info->dlpi_phnum; i++) {
    if (info->dlpi_phdr[i].p_type == PT_DYNAMIC) {
      dynamic = reinterpret_cast<const Elf64_Dyn*>(info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
    }
  }
  REQUIRE(dynamic != nullptr);
  const Elf64_Rela* relocations = nullptr;
  size_t size = 0;
  for (; dynamic->d_tag != DT_NULL; dynamic++) {
    if (dynamic->d_tag == DT_JMPREL) {
      // glibc has added the base address already.
      const uintptr_t addr = dynamic->d_un.d_ptr;
      relocations = reinterpret_cast<const Elf64_Rela*>(
          addr < info->dlpi_addr ? info->dlpi_addr + addr : addr);
    } else if (dynamic->d_tag == DT_PLTRELSZ) {
      size = dynamic->d_un.d_val;
    }
  }
  const size_t page_size = getpagesize();
  for (size_t i = 0; i < size / sizeof(Elf64_Rela); i++) {
    auto* slot = reinterpret_cast<void**>(info->dlpi_addr + relocations[i].r_offset);
    Dl_info target;
    if (dladdr(*slot, &target) == 0 || strstr(target.dli_fname, "/libc.so") == nullptr) {
      continue;
    }
    uint32_t code[] = {
        0x580000d1,  // ldr x17, &code[6]
        0xf9400230,  // ldr x16, [x17]
        0x91000610,  // add x16, x16, #1
        0xf9000230,  // str x16, [x17]
        0x58000090,  // ldr x16, &code[8]
        0xd61f0200,  // br x16
        0,           // &g_num_calls
        0,
        0,  // The function that was there.
        0,
    };
    const uint64_t* counter = &g_num_calls;
    memcpy(&code[6], &counter, sizeof(counter));
    memcpy(&code[8], slot, sizeof(*slot));
    memcpy(library->code, code, sizeof(code));
    // The linker has made the GOT read-only.
    void* page = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(slot) & -page_size);
    REQUIRE(mprotect(page, page_size, PROT_READ | PROT_WRITE) == 0);
    *slot = library->code;
    REQUIRE(mprotect(page, page_size, PROT_READ) == 0);
    library->code += sizeof(code);
    library->num_hooks++;
  }
  return 1;
}

TEST(DigitalisHostCallRedirect, GuestFunctionsInGotOfHostLibrary) {
  auto run = [] {
    InitBerberis();
    TemporaryDir dir;
    const std::string file = std::string(dir.path) + "/file",
                      link = std::string(dir.path) + "/link";
    REQUIRE(symlink(file.c_str(), link.c_str()) == 0);

    constexpr size_t kCodeSize = 1 << 16;
    void* code =
        mmap(nullptr, kCodeSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    REQUIRE(code != MAP_FAILED);
    GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(code), kCodeSize);
    HookedLibrary library{.name = "/libbase.so", .code = static_cast<char*>(code)};
    REQUIRE(dl_iterate_phdr(HookLibcFunctions, &library) == 1);
    REQUIRE(library.num_hooks > 10);

    // More than one read, and more than a page.
    const std::string content(300'000, 'x');
    REQUIRE(android::base::WriteStringToFile(content, file));
    REQUIRE(g_num_calls > 0);
    std::string result;
    REQUIRE(android::base::ReadFileToString(file, &result));  // Needs fstat for the size.
    REQUIRE(result == content);
    REQUIRE(android::base::Readlink(link, &result));
    REQUIRE(result == file);

    // O_NOFOLLOW is a different bit for the guest.
    REQUIRE(android::base::ReadFileToString(link, &result, /* follow_symlinks= */ true));
    errno = 0;
    const bool follows =
        android::base::ReadFileToString(link, &result, /* follow_symlinks= */ false);
    const int link_error = errno;
    REQUIRE(!follows);
    REQUIRE(link_error == ELOOP);
    errno = 0;
    const bool exists = android::base::ReadFileToString(file + "2", &result);
    const int file_error = errno;
    REQUIRE(!exists);
    REQUIRE(file_error == ENOENT);

    REQUIRE(unlink(file.c_str()) == 0);
    REQUIRE(unlink(link.c_str()) == 0);
    REQUIRE(rmdir(dir.path) == 0);
    _exit(0);
  };
  EXPECT_EXIT(run(), ::testing::ExitedWithCode(0), "");
}

int g_num_host_calls;

int HostFunction() {
  g_num_host_calls++;
  REQUIRE(g_num_host_calls <= 2);  // See below.
  return 42;
}

// Only a guest function that was called like this may call host functions. This one is not in a
// system library, for which the guest might have a copy.
TEST(DigitalisHostCallRedirect, OtherGuestFunctionsCannotCallHostFunctions) {
  auto run = [] {
    InitBerberis();
    alignas(8) static uint32_t code[] = {
        0x58000050,  // ldr x16, &code[2]
        0xd61f0200,  // br x16
        0,           // HostFunction
        0,
    };
    auto* function = &HostFunction;
    memcpy(&code[2], &function, sizeof(function));
    GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(code), sizeof(code));
    int (*volatile by_address)() = reinterpret_cast<int (*)()>(code);
    REQUIRE(by_address() == 42);
    REQUIRE(by_address() == 42);  // Remembers the function.
    REQUIRE(g_num_host_calls == 2);
    fprintf(stderr, "now by the guest\n");
    REQUIRE(prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) == 0);  // A core dump takes minutes.
    GuestCall().RunVoid(ToGuestAddr(code));
    _exit(0);
  };
  EXPECT_EXIT(run(), ::testing::KilledBySignal(SIGSEGV), "now by the guest\n");
}

}  // namespace

}  // namespace berberis

#endif  // defined(__x86_64__)
