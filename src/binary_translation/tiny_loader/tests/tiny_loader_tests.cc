/*
 * Copyright (C) 2017 The Android Open Source Project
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

#include "berberis/tiny_loader/tiny_loader.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#include <sys/mman.h>
#include <sys/user.h>
#include <unistd.h>

#include "berberis/base/file.h"
#include "berberis/base/page_size.h"
#include "berberis/base/stringprintf.h"

namespace {

const constexpr char* kTestSymbolName = "tiny_symbol";
const constexpr char* kTestLibInvalidElfClassName = "libtinytest_invalid_elf_class.so";
const constexpr char* kTestLibGnuName = "libtinytest.so";
const constexpr char* kTestLibSysvName = "libtinytest_sysv.so";
const constexpr char* kTestExecutableName = "tiny_static_executable";
constexpr size_t kTestLibGnuLoadSize = 0x3000;

#if defined(__LP64__)
constexpr uintptr_t kStaticExecutableEntryPoint = 0x1'ce00;
constexpr const char* kTestFilesDir = "/tiny_loader/tests/files/64/";
#else
constexpr uintptr_t kStaticExecutableEntryPoint = 0x41'0f30;
constexpr const char* kTestFilesDir = "/tiny_loader/tests/files/32/";
#endif

void AssertLoadedElfFilesEqual(const LoadedElfFile& actual, const LoadedElfFile& expected) {
  ASSERT_EQ(actual.e_type(), expected.e_type());
  ASSERT_EQ(actual.base_addr(), expected.base_addr());
  ASSERT_EQ(actual.load_bias(), expected.load_bias());
  ASSERT_EQ(actual.entry_point(), expected.entry_point());
  ASSERT_EQ(actual.phdr_table(), expected.phdr_table());
  ASSERT_EQ(actual.phdr_count(), expected.phdr_count());
}

bool GetTestElfFilepath(const char* name, std::string* real_path, std::string* error_msg) {
  std::string path = berberis::GetExecutableDirectory();
  path += kTestFilesDir;

  std::string out_path;
  if (!berberis::Realpath(path.c_str(), &out_path)) {
    *error_msg = berberis::StringPrintf("Failed to get realpath for \"%s\"", path.c_str());
    return false;
  }

  out_path += "/";
  out_path += name;

  if (!berberis::Realpath(out_path, real_path)) {
    *error_msg = berberis::StringPrintf("\"%s\": does not exist", out_path.c_str());
    return false;
  }

  return true;
}

void TestLoadLibrary(const char* test_library_name) {
  LoadedElfFile loaded_elf_file;
  std::string error_msg;
  std::string elf_filepath;
  ASSERT_TRUE(GetTestElfFilepath(test_library_name, &elf_filepath, &error_msg)) << error_msg;
  ASSERT_TRUE(TinyLoader::LoadFromFile(elf_filepath.c_str(), &loaded_elf_file, &error_msg))
      << error_msg;

  // Get AT_BASE -> note that even though linker does not use
  // AT_BASE this is needed for dynamic vdso and passed to the linker
  // as AT_SYSINFO_EHDR
  void* base_addr = loaded_elf_file.base_addr();
  ElfAddr load_bias = loaded_elf_file.load_bias();
  ASSERT_TRUE(base_addr != nullptr);
  ASSERT_TRUE(std::bit_cast<void*>(load_bias) == base_addr);
  ASSERT_TRUE(loaded_elf_file.phdr_table() != nullptr);
  ASSERT_EQ(loaded_elf_file.phdr_count(), 9U);
  void* symbol_addr = loaded_elf_file.FindSymbol(kTestSymbolName);
  ASSERT_TRUE(symbol_addr != nullptr);
  ASSERT_TRUE(static_cast<uint8_t*>(symbol_addr) > static_cast<uint8_t*>(base_addr));

  std::vector<std::pair<std::string, void*>> symbols;
  loaded_elf_file.ForEachSymbol([&symbols](const char* name, void* address, const ElfSym* s) {
    if (s->st_size != 0) {
      symbols.emplace_back(std::string(name), address);
    }
  });

  ASSERT_EQ(1U, symbols.size());
  ASSERT_EQ(kTestSymbolName, symbols.begin()->first);
  ASSERT_EQ(symbol_addr, symbols.begin()->second);

  // AT_ENTRY for this file is 0
  ASSERT_TRUE(loaded_elf_file.entry_point() == nullptr);

  ASSERT_EQ(ET_DYN, loaded_elf_file.e_type());

  ASSERT_NE(nullptr, loaded_elf_file.dynamic());

  // The second part of the test - to Load this file from already mapped memory.
  // Check that resulted loaded_elf_file is effectively the same
  LoadedElfFile memory_elf_file;
  ASSERT_TRUE(TinyLoader::LoadFromMemory(
      elf_filepath.c_str(), base_addr, berberis::kPageSize, &memory_elf_file, &error_msg))
      << error_msg;
  AssertLoadedElfFilesEqual(memory_elf_file, loaded_elf_file);
  void* memory_symbol_addr = memory_elf_file.FindSymbol(kTestSymbolName);
  ASSERT_EQ(symbol_addr, memory_symbol_addr);
}

}  // namespace

TEST(tiny_loader, library_gnu_hash) {
  TestLoadLibrary(kTestLibGnuName);
}

TEST(tiny_loader, library_sysv_hash) {
  TestLoadLibrary(kTestLibSysvName);
}

TEST(tiny_loader, CalculateLoadSize) {
  std::string error_msg;
  std::string elf_filepath;
  ASSERT_TRUE(GetTestElfFilepath(kTestLibGnuName, &elf_filepath, &error_msg)) << error_msg;
  size_t size = TinyLoader::CalculateLoadSize(elf_filepath.c_str(), &error_msg);
  EXPECT_EQ(size, kTestLibGnuLoadSize);
}

TEST(tiny_loader, CalculateLoadBias) {
  LoadedElfFile loaded_elf_file;
  std::string error_msg;
  std::string elf_filepath;
  ASSERT_TRUE(GetTestElfFilepath(kTestLibGnuName, &elf_filepath, &error_msg)) << error_msg;
  ASSERT_TRUE(TinyLoader::LoadFromFile(elf_filepath.c_str(), &loaded_elf_file, &error_msg))
      << error_msg;

  const void* load_ptr = loaded_elf_file.base_addr();
  size_t size = TinyLoader::CalculateLoadSize(elf_filepath.c_str(), &error_msg);
  ASSERT_NE(size, 0U) << error_msg;

  std::optional<uintptr_t> load_bias =
      TinyLoader::CalculateLoadBias(elf_filepath.c_str(), load_ptr, size, &error_msg);
  ASSERT_TRUE(load_bias.has_value()) << error_msg;
  EXPECT_EQ(load_bias.value(), std::bit_cast<uintptr_t>(load_ptr));
  EXPECT_EQ(error_msg, "") << error_msg;
}

TEST(tiny_loader, library_invalid_elf_class) {
  LoadedElfFile loaded_elf_file;
  std::string error_msg;
  std::string elf_filepath;
  ASSERT_TRUE(GetTestElfFilepath(kTestLibInvalidElfClassName, &elf_filepath, &error_msg))
      << error_msg;
  ASSERT_FALSE(TinyLoader::LoadFromFile(elf_filepath.c_str(), &loaded_elf_file, &error_msg));
#if defined(__LP64__)
  std::string expected_error_msg =
      "\"" + elf_filepath + "\" ELFCLASS32 is not supported, expected ELFCLASS64.";
#else
  std::string expected_error_msg =
      "\"" + elf_filepath + "\" ELFCLASS64 is not supported, expected ELFCLASS32.";
#endif
  ASSERT_EQ(expected_error_msg, error_msg);
}

// A static executable whose zero-initialized data has a segment of its own, as the linker makes it
// for a program without initialized data. Nothing in the file belongs to that segment, and its
// offset is behind the end of the file.
TEST(tiny_loader, segment_without_file_bytes) {
  constexpr uintptr_t kBase = 0x2000'0000;
  constexpr size_t kLoadSize = 0x4000;
  struct {
    ElfEhdr header;
    ElfPhdr segments[3];
  } file{};
  memcpy(file.header.e_ident, ELFMAG, SELFMAG);
  file.header.e_ident[EI_CLASS] = kSupportedElfClass;
  file.header.e_ident[EI_DATA] = ELFDATA2LSB;
  file.header.e_type = ET_EXEC;
  file.header.e_version = EV_CURRENT;
  file.header.e_entry = kBase;
  file.header.e_phoff = offsetof(decltype(file), segments);
  file.header.e_phnum = 3;
  file.header.e_shentsize = sizeof(ElfShdr);
  file.header.e_shstrndx = 1;
  file.segments[0].p_type = PT_LOAD;
  file.segments[0].p_flags = PF_R;
  file.segments[0].p_vaddr = kBase;
  file.segments[0].p_filesz = file.segments[0].p_memsz = sizeof(file);
  file.segments[1].p_type = PT_LOAD;
  file.segments[1].p_flags = PF_R | PF_W;
  file.segments[1].p_offset = 0x12010;
  file.segments[1].p_vaddr = kBase + 0x2010;
  file.segments[1].p_memsz = 0x1800;
  // An empty segment changes nothing, not even the page that it is in.
  file.segments[2] = file.segments[1];
  file.segments[2].p_vaddr = kBase + 0x10;
  file.segments[2].p_memsz = 0;

  std::string path = ::testing::TempDir() + "/tiny-loader-XXXXXX";
  int fd = mkstemp(path.data());
  ASSERT_GE(fd, 0);
  ASSERT_EQ(write(fd, &file, sizeof(file)), static_cast<ssize_t>(sizeof(file)));

  LoadedElfFile loaded_elf_file;
  std::string error_msg;
  ASSERT_TRUE(TinyLoader::LoadFromFile(path.c_str(), &loaded_elf_file, &error_msg)) << error_msg;
  auto* memory = std::bit_cast<uint8_t*>(kBase);
  EXPECT_EQ(loaded_elf_file.base_addr(), memory);
  EXPECT_EQ(memcmp(memory, &file, sizeof(file)), 0);
  for (size_t i = 0x2000; i < kLoadSize; ++i) {
    ASSERT_EQ(memory[i], 0) << i;
  }
  memory[0x2010] = 1;
  memory[0x380f] = 1;
  EXPECT_EQ(munmap(memory, kLoadSize), 0);

  // Bytes that the file does not have are still an error.
  file.segments[1].p_filesz = 1;
  ASSERT_EQ(pwrite(fd, &file, sizeof(file), 0), static_cast<ssize_t>(sizeof(file)));
  EXPECT_FALSE(TinyLoader::LoadFromFile(path.c_str(), &loaded_elf_file, &error_msg));
  munmap(memory, kLoadSize);
  close(fd);
  unlink(path.c_str());
}

TEST(tiny_loader, binary) {
  LoadedElfFile loaded_elf_file;
  std::string error_msg;

  std::string elf_filepath;
  ASSERT_TRUE(GetTestElfFilepath(kTestExecutableName, &elf_filepath, &error_msg)) << error_msg;
  ASSERT_TRUE(TinyLoader::LoadFromFile(elf_filepath.c_str(), &loaded_elf_file, &error_msg))
      << error_msg;

  ASSERT_EQ(std::bit_cast<void*>(kStaticExecutableEntryPoint), loaded_elf_file.entry_point());
  ASSERT_EQ(ET_EXEC, loaded_elf_file.e_type());

  ASSERT_NE(nullptr, loaded_elf_file.phdr_table());

  ASSERT_EQ(nullptr, loaded_elf_file.dynamic());

  auto load_ptr = loaded_elf_file.base_addr();

  // The second part of the test - to Load this file from already mapped memory.
  // Check that resulted loaded_elf_file is effectively the same
  LoadedElfFile memory_elf_file;
  ASSERT_TRUE(TinyLoader::LoadFromMemory(elf_filepath.c_str(),
                                         loaded_elf_file.base_addr(),
                                         berberis::kPageSize,
                                         &memory_elf_file,
                                         &error_msg))
      << error_msg;
  AssertLoadedElfFilesEqual(memory_elf_file, loaded_elf_file);

  std::optional<uintptr_t> load_bias = TinyLoader::CalculateLoadBias(
      elf_filepath.c_str(), load_ptr, berberis::kPageSize, &error_msg);
  ASSERT_TRUE(load_bias.has_value()) << error_msg;
  EXPECT_EQ(load_bias.value(), 0U);
  EXPECT_EQ(error_msg, "") << error_msg;
}
