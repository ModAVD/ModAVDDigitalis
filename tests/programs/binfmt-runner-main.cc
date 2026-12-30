// SPDX-License-Identifier: Apache-2.0
// Hosted CI-only entry: the normal product Run() and runtime are unchanged.
// The native interpreter appends two host-only settings after the original
// environment and passes its original length. Forward those exact original
// entries and original argv to the ordinary guest loader.
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <string>
#include <vector>
#if defined(__GLIBC__)
#include <malloc.h>
#endif

#include "berberis/program_runner/program_runner.h"

int main(int argc, char* argv[], char* envp[]) {
  // Host-only prefix: original environment length and kernel filename.
  const char* name = nullptr;
  if (argc == 5) {
    if (!std::strcmp(argv[4], "b6-arm-replacement") ||
        !std::strcmp(argv[4], "b6-arm-replacement-empty")) {
      name = "./b6-arm-target";
    } else if (!std::strcmp(argv[4], "b7-replace-basename")) {
      name = "arm-target";
    } else if (!std::strcmp(argv[4], "b7-replace-label")) {
      name = "ordinary-worker";
    } else if (!std::strcmp(argv[4], "b7-replace-text-name")) {
      name = "./display-name.txt";
    } else if (!std::strcmp(argv[4], "last-replacement")) {
      name = "a-name-of-its-own";
    } else if (!std::strcmp(argv[4], "b7-replace-distinct-executable-name")) {
      name = "./other-program";
    }
  }
  if (!name || std::strcmp(argv[3], name) != 0) {
    std::fputs("B6 exec fixture environment not prepared: unexpected runner arguments\n", stderr);
    return 125;
  }
  char* end = nullptr;
  long count = std::strtol(argv[1], &end, 10);
  if (!end || end == argv[1] || *end || count < 0 || count > 64 || !envp) {
    std::fputs("B6 exec fixture environment not prepared: original environment length\n", stderr);
    return 125;
  }
  std::vector<std::string> original;
  for (long i = 0; i < count; ++i) {
    if (!envp[i]) {
      std::fputs("B6 exec fixture environment not prepared: truncated original environment\n", stderr);
      return 125;
    }
    original.emplace_back(envp[i]);
  }
  if (!envp[count] || !envp[count + 1] || envp[count + 2] ||
      (std::strcmp(envp[count], "BERBERIS_MODE=interpret-only") != 0 &&
       std::strcmp(envp[count], "BERBERIS_MODE=lite-translate-or-interpret") != 0 &&
       std::strcmp(envp[count], "BERBERIS_MODE=two-gear") != 0) ||
      std::strncmp(envp[count + 1], "LD_LIBRARY_PATH=", 16) != 0) {
    std::fputs("B6 exec fixture environment not prepared: missing separate host configuration\n", stderr);
    return 125;
  }
  std::vector<char*> guest_env;
  for (auto& item : original) guest_env.push_back(item.data());
  guest_env.push_back(nullptr);
#if defined(__GLIBC__)
  mallopt(M_MMAP_THRESHOLD, 0);
  mallopt(M_TRIM_THRESHOLD, -1);
#endif
  std::string error;
  const char* guest_argv[] = {argv[3], argv[4], nullptr};
  if (!berberis::Run(argv[2], nullptr, nullptr, argc - 3, guest_argv, guest_env.data(), &error)) {
    std::fprintf(stderr, "B6 exec fixture runner failed: %s\n", error.c_str());
    return 125;
  }
  return 125;
}
