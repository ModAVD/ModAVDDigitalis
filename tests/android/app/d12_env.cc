// SPDX-License-Identifier: Apache-2.0
#include <android/asset_manager_jni.h>
#include <android/bitmap.h>
#include <android/native_window_jni.h>
#include <android/sharedmem_jni.h>
#include <android/sharedmem.h>
#include <jni.h>
#include <android/fdsan.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>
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
extern "C" JNIEXPORT jstring JNICALL Java_org_modavd_digitalis_testapp_D12_descriptor(
    JNIEnv* e, jclass, jint fd) {
  // A Java object owns this fd for the entire call. Observe its ownership and
  // consume the single fixture byte; never close or retag a borrowed fd.
  auto owner = reinterpret_cast<uint64_t(*)(int)>(dlsym(RTLD_DEFAULT, "android_fdsan_get_owner_tag"));
  if(!owner || fd<0) return e->NewStringUTF("no fd/observer");
  const auto tag=owner(fd);
  unsigned char data=0;
  if((tag>>56) != ANDROID_FDSAN_OWNER_TYPE_PARCELFILEDESCRIPTOR || read(fd,&data,1)!=1 || owner(fd)!=tag)
    return e->NewStringUTF("bad owner or pipe value");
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
