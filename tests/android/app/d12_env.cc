// SPDX-License-Identifier: Apache-2.0
#include <android/asset_manager_jni.h>
#include <android/bitmap.h>
#include <android/native_window_jni.h>
#include <android/sharedmem_jni.h>
#include <android/sharedmem.h>
#include <jni.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <string>

extern "C" JNIEXPORT jstring JNICALL Java_org_modavd_digitalis_testapp_D12_asset(
    JNIEnv* e, jclass, jobject manager, jboolean mutant) {
  AAssetManager* m = AAssetManager_fromJava(e, manager);
  AAsset* a = m ? AAssetManager_open(m, mutant ? "d12-mutant.txt" : "d12.txt", AASSET_MODE_STREAMING) : nullptr;
  if (!a) return e->NewStringUTF("no asset");
  char data[40]{};
  const auto len = AAsset_getLength64(a);
  const int got = AAsset_read(a, data, sizeof(data));
  char tail;
  const int eof = AAsset_read(a, &tail, 1);
  AAsset_close(a);
  if (len != got || got < 0 || got >= static_cast<int>(sizeof(data)) || eof != 0)
    return e->NewStringUTF("bad length/EOF");
  return e->NewStringUTF(data);
}
extern "C" JNIEXPORT jstring JNICALL Java_org_modavd_digitalis_testapp_D12_bitmap(
    JNIEnv* e, jclass, jobject bitmap) {
  AndroidBitmapInfo info{};
  if (AndroidBitmap_getInfo(e, bitmap, &info) || info.width != 2 || info.height != 1 ||
      info.format != ANDROID_BITMAP_FORMAT_RGBA_8888 || info.stride < 8)
    return e->NewStringUTF("bad bitmap info");
  void* pixels = nullptr;
  if (AndroidBitmap_lockPixels(e, bitmap, &pixels) || !pixels)
    return e->NewStringUTF("bad bitmap lock");
  auto* p = static_cast<uint8_t*>(pixels);
  char data[28];
  snprintf(data, sizeof(data), "%02x%02x%02x%02x,%02x%02x%02x%02x",
           p[0],p[1],p[2],p[3],p[4],p[5],p[6],p[7]);
  if (AndroidBitmap_unlockPixels(e, bitmap)) return e->NewStringUTF("bad unlock");
  return e->NewStringUTF(data);
}
extern "C" JNIEXPORT jstring JNICALL Java_org_modavd_digitalis_testapp_D12_window(
    JNIEnv* e, jclass, jobject surface) {
  auto* w = ANativeWindow_fromSurface(e, surface);
  if (!w) return e->NewStringUTF("no window");
  char data[40];
  snprintf(data, sizeof(data), "%d,%d", ANativeWindow_getWidth(w), ANativeWindow_getHeight(w));
  ANativeWindow_release(w);
  return e->NewStringUTF(data);
}
// The control: a descriptor that no host object owns. The same system call must
// really close it. Other threads of the app can open a file at any time and get
// the lowest free number, so close a high number that nobody else is given.
static const char* CloseOwnDescriptor() {
  int own[2];
  if (pipe2(own, O_CLOEXEC)) return "own fd: no pipe";
  const char* problem = nullptr;
  const int high = fcntl(own[0], F_DUPFD_CLOEXEC, 900);
  if (high < 900 || fcntl(high, F_GETFD) < 0) {
    problem = "own fd: no duplicate";
  } else if (syscall(SYS_close, high) != 0) {
    problem = "own fd: close failed";
  } else {
    errno = 0;
    if (fcntl(high, F_GETFD) != -1) problem = "own fd: still open";
    else if (errno != EBADF) problem = "own fd: not EBADF";
  }
  close(own[0]);
  close(own[1]);
  return problem;
}
// The crash handler of the host's libc is installed for SIGSTKFLT in every app. The
// guest has to see an action there, can put its own in its place, and gets the same
// one back when it installs what it has read. Crash reporters do exactly that.
static const char* HostHandlerComesBack() {
  struct sigaction host{}, seen{}, ignore{};
  ignore.sa_handler = SIG_IGN;
  if (sigaction(SIGSTKFLT, nullptr, &host)) return "host handler: no answer";
  if (!(host.sa_flags & SA_SIGINFO) || host.sa_sigaction == nullptr) return "host handler: not visible";
  if (sigaction(SIGSTKFLT, &ignore, &seen)) return "host handler: not replaced";
  if (seen.sa_sigaction != host.sa_sigaction) return "host handler: another one was replaced";
  if (sigaction(SIGSTKFLT, &host, &seen)) return "host handler: not restored";
  if (seen.sa_handler != SIG_IGN) return "host handler: own action not seen";
  if (sigaction(SIGSTKFLT, nullptr, &seen) || seen.sa_sigaction != host.sa_sigaction || seen.sa_flags != host.sa_flags)
    return "host handler: not the same any more";
  return nullptr;
}
extern "C" JNIEXPORT jstring JNICALL Java_org_modavd_digitalis_testapp_D12_descriptor(
    JNIEnv* e, jclass, jint fd) {
  // Java made this pipe, and ParcelFileDescriptor tagged its read end in the
  // host's fdsan table. The translator must answer the guest's close with 0 and
  // leave the descriptor open for its owner (RunGuestSyscall___NR_close). The
  // guest's libc has a table of its own and cannot see that tag, so check only
  // what the kernel says. Java closes the descriptor afterwards.
  if (fd < 0 || fcntl(fd, F_GETFD) < 0) return e->NewStringUTF("java fd: not open");
  if (syscall(SYS_close, fd) != 0) return e->NewStringUTF("java fd: close failed");
  if (fcntl(fd, F_GETFD) < 0) return e->NewStringUTF("java fd: closed by the guest");
  // The byte that Java wrote shows that this is still the same pipe.
  unsigned char data = 0;
  if (read(fd, &data, 1) != 1) return e->NewStringUTF("java fd: no byte");
  if (const char* problem = CloseOwnDescriptor()) return e->NewStringUTF(problem);
  if (const char* problem = HostHandlerComesBack()) return e->NewStringUTF(problem);
  char receipt[32]; snprintf(receipt,sizeof(receipt),"pfd:%u",unsigned(data));
  return e->NewStringUTF(receipt);
}
extern "C" JNIEXPORT jstring JNICALL Java_org_modavd_digitalis_testapp_D12_shared(
    JNIEnv* e, jclass, jobject memory) {
  int fd = ASharedMemory_dupFromJava(e, memory);
  if (fd < 0) return e->NewStringUTF("bad shared fd");
  const auto len = ASharedMemory_getSize(fd);
  void* ptr = len == 4096 ? mmap(nullptr, len, PROT_READ, MAP_SHARED, fd, 0) : MAP_FAILED;
  close(fd);
  if (ptr == MAP_FAILED) return e->NewStringUTF("bad length/map");
  char data[32];
  auto* p = static_cast<uint8_t*>(ptr);
  snprintf(data, sizeof(data), "%zu:%02x:%02x", len, p[17], p[3997]);
  munmap(ptr, len);
  return e->NewStringUTF(data);
}
