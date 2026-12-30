// SPDX-License-Identifier: Apache-2.0
// Test-only link guards for the owned fake-JVM fixture. No guest loader,
// namespace implementation, library lookup or real locale operation is
// provided by this host-only test. Accidental calls MUST fail loudly.
#include <cstdio>
#include <cstdlib>

#include "berberis/guest_loader/guest_loader.h"
#include "gtest/gtest.h"

namespace berberis {
namespace {
[[noreturn]] void UnexpectedLoaderCall(const char* operation) {
  ADD_FAILURE() << "C9 fixture unexpectedly entered guest loader: " << operation;
  std::fprintf(stderr, "C9 unexpected guest loader call: %s\n", operation);
  std::fflush(nullptr);
  std::abort();
}
}  // namespace

GuestLoader* GuestLoader::GetInstance() {
  UnexpectedLoaderCall("GetInstance");
}
android_namespace_t* GuestLoader::GetExportedNamespace(const char*) {
  UnexpectedLoaderCall("GetExportedNamespace");
}
GuestAddr GuestLoader::DlSym(void*, const char*) {
  UnexpectedLoaderCall("DlSym");
}
void* GuestLoader::DlOpenExt(const char*, int, const android_dlextinfo*) {
  UnexpectedLoaderCall("DlOpenExt");
}
}  // namespace berberis
