// SPDX-License-Identifier: Apache-2.0
// Hosted, disposable CI interpreter for only the two owned B6 ELF probes.
// Kernel P preserves the original argv[0]. Preserve the exact original
// environment, append host settings after it, and tell the test runner
// where the original environment ends.
#define _GNU_SOURCE
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef B6_RUNNER
#error configured by hosted CI setup
#endif

int main(int argc, char* argv[], char* envp[]) {
  char cwd[PATH_MAX], actual[PATH_MAX], original[PATH_MAX];
  const size_t n = strlen(B6_WORK);
  if (argc != 4 || strcmp(argv[2], "./b6-arm-target") ||
      (strcmp(argv[3], "b6-arm-replacement") &&
       strcmp(argv[3], "b6-arm-replacement-empty")) ||
      !getcwd(cwd, sizeof(cwd)) ||
      strncmp(cwd, B6_WORK, n) || cwd[n] != '/' ||
      strncmp(cwd + n + 1, "syscall-", 8) ||
      strchr(cwd + n + 1, '/') ||
      !realpath(argv[1], actual) || !realpath(argv[2], original) ||
      strcmp(actual, original)) {
    fputs("B6 exec fixture environment not prepared: binfmt arguments or work directory differ\n", stderr);
    return 125;
  }
  char* forwarded[67];
  size_t count = 0;
  if (envp) {
    for (; envp[count]; ++count) {
      // The probes supply a literal marker or no environment. Never pass a
      // conflicting host setting to the native runtime, or log guest values.
      if (count == 64 || !strncmp(envp[count], "LD_LIBRARY_PATH=", 16) ||
          !strncmp(envp[count], "BERBERIS_MODE=", 14)) {
        fputs("B6 exec fixture environment not prepared: conflicting or oversized original environment\n", stderr);
        return 125;
      }
      forwarded[count] = envp[count];
    }
  }
  forwarded[count] = B6_MODE_ENV;
  forwarded[count + 1] = B6_LIBS_ENV;
  forwarded[count + 2] = NULL;
  char length[16];
  if (snprintf(length, sizeof(length), "%zu", count) <= 0) return 125;
  char* next[] = {
    B6_RUNNER, length, argv[1], argv[2], argv[3], NULL
  };
  execve(B6_RUNNER, next, forwarded);
  perror("B6 exec fixture environment not prepared: test runner");
  return 125;
}
