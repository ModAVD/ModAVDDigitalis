// SPDX-License-Identifier: Apache-2.0
#include <jni.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>

#if !defined(__aarch64__)
#error The fixture must be AArch64, not a native x86 copy.
#endif

namespace {
JavaVM* vm = nullptr;
jlong RegisteredCalc(JNIEnv*, jclass, jlong x) { return x ^ 0x0102030405060708LL; }
jmethodID Method(JNIEnv* env, jclass type, const char* name, const char* signature) {
  return env->GetStaticMethodID(type, name, signature);
}
}  // namespace

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* java_vm, void*) {
  JNIEnv* env = nullptr;
  if (java_vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK || !env) {
    return JNI_ERR;
  }
  vm = java_vm;
  jclass c = env->FindClass("org/modavd/digitalis/testapp/Probe");
  if (!c) return JNI_ERR;
  const JNINativeMethod methods[] = {
    {const_cast<char*>("registeredCalc"), const_cast<char*>("(J)J"),
     reinterpret_cast<void*>(RegisteredCalc)}
  };
  if (env->RegisterNatives(c, methods, 1) != JNI_OK) return JNI_ERR;
  return JNI_VERSION_1_6;
}

extern "C" JNIEXPORT jboolean JNICALL Java_org_modavd_digitalis_testapp_Probe_nativeBoolean(
    JNIEnv* env, jclass cls, jboolean x) {
  jmethodID method = Method(env, cls, "cbBoolean", "(Z)Z");
  if (!method) return 0;
  jboolean returned = env->CallStaticBooleanMethod(cls, method, x);
  return returned;
}

extern "C" JNIEXPORT jbyte JNICALL Java_org_modavd_digitalis_testapp_Probe_nativeByte(
    JNIEnv* env, jclass cls, jbyte x) {
  jmethodID method = Method(env, cls, "cbByte", "(B)B");
  if (!method) return 0;
  jbyte returned = env->CallStaticByteMethod(cls, method, x);
  return static_cast<jbyte>(returned - 3);
}

extern "C" JNIEXPORT jchar JNICALL Java_org_modavd_digitalis_testapp_Probe_nativeChar(
    JNIEnv* env, jclass cls, jchar x) {
  jmethodID method = Method(env, cls, "cbChar", "(C)C");
  if (!method) return 0;
  jchar returned = env->CallStaticCharMethod(cls, method, x);
  return static_cast<jchar>(returned ^ 0x00ff);
}

extern "C" JNIEXPORT jshort JNICALL Java_org_modavd_digitalis_testapp_Probe_nativeShort(
    JNIEnv* env, jclass cls, jshort x) {
  jmethodID method = Method(env, cls, "cbShort", "(S)S");
  if (!method) return 0;
  jshort returned = env->CallStaticShortMethod(cls, method, x);
  return static_cast<jshort>(returned - 17);
}

extern "C" JNIEXPORT jint JNICALL Java_org_modavd_digitalis_testapp_Probe_nativeInt(
    JNIEnv* env, jclass cls, jint x) {
  jmethodID method = Method(env, cls, "cbInt", "(I)I");
  if (!method) return 0;
  jint returned = env->CallStaticIntMethod(cls, method, x);
  return returned ^ 0x01020304;
}

extern "C" JNIEXPORT jlong JNICALL Java_org_modavd_digitalis_testapp_Probe_nativeLong(
    JNIEnv* env, jclass cls, jlong x) {
  jmethodID method = Method(env, cls, "cbLong", "(J)J");
  if (!method) return 0;
  jlong returned = env->CallStaticLongMethod(cls, method, x);
  return returned ^ 0x0102030405060708LL;
}

extern "C" JNIEXPORT jfloat JNICALL Java_org_modavd_digitalis_testapp_Probe_nativeFloat(
    JNIEnv* env, jclass cls, jfloat x) {
  jmethodID method = Method(env, cls, "cbFloat", "(F)F");
  if (!method) return 0;
  jfloat returned = env->CallStaticFloatMethod(cls, method, x);
  return returned + 1.25f;
}

extern "C" JNIEXPORT jdouble JNICALL Java_org_modavd_digitalis_testapp_Probe_nativeDouble(
    JNIEnv* env, jclass cls, jdouble x) {
  jmethodID method = Method(env, cls, "cbDouble", "(D)D");
  if (!method) return 0;
  jdouble returned = env->CallStaticDoubleMethod(cls, method, x);
  return returned + 0.25;
}

extern "C" JNIEXPORT jstring JNICALL Java_org_modavd_digitalis_testapp_Probe_nativeObject(
    JNIEnv* env, jclass cls, jstring x) {
  jmethodID method = Method(env, cls, "cbObject", "(Ljava/lang/String;)Ljava/lang/String;");
  if (!method) return nullptr;
  auto returned = static_cast<jstring>(env->CallStaticObjectMethod(cls, method, x));
  if (!returned || env->ExceptionCheck()) return nullptr;
  const char* chars = env->GetStringUTFChars(returned, nullptr);
  if (!chars) return nullptr;
  std::string result(chars);
  env->ReleaseStringUTFChars(returned, chars);
  result += "|native";
  return env->NewStringUTF(result.c_str());
}

extern "C" JNIEXPORT void JNICALL Java_org_modavd_digitalis_testapp_Probe_nativeVoid(
    JNIEnv* env, jclass cls, jint x) {
  jmethodID method = Method(env, cls, "cbVoid", "(I)V");
  if (method) env->CallStaticVoidMethod(cls, method, x ^ 0x0f0f0f0f);
}

extern "C" JNIEXPORT jlong JNICALL Java_org_modavd_digitalis_testapp_Probe_nativeStack(
    JNIEnv* env, jclass cls, jlong l0, jdouble d0, jlong l1, jdouble d1, jlong l2, jdouble d2, jlong l3, jdouble d3, jlong l4, jdouble d4, jlong l5, jdouble d5, jlong l6, jdouble d6, jlong l7, jdouble d7, jlong l8, jdouble d8, jlong l9, jdouble d9) {
  jlong sum = (1LL*l0 + 17LL*static_cast<jlong>(d0*4)) +
      (2LL*l1 + 18LL*static_cast<jlong>(d1*4)) +
      (3LL*l2 + 19LL*static_cast<jlong>(d2*4)) +
      (4LL*l3 + 20LL*static_cast<jlong>(d3*4)) +
      (5LL*l4 + 21LL*static_cast<jlong>(d4*4)) +
      (6LL*l5 + 22LL*static_cast<jlong>(d5*4)) +
      (7LL*l6 + 23LL*static_cast<jlong>(d6*4)) +
      (8LL*l7 + 24LL*static_cast<jlong>(d7*4)) +
      (9LL*l8 + 25LL*static_cast<jlong>(d8*4)) +
      (10LL*l9 + 26LL*static_cast<jlong>(d9*4));
  jmethodID method = Method(env, cls, "cbStack", "(JDJDJDJDJDJDJDJDJDJD)J");
  if (!method) return 0;
  jlong returned = env->CallStaticLongMethod(cls, method, l0, d0, l1, d1, l2, d2, l3, d3, l4, d4, l5, d5, l6, d6, l7, d7, l8, d8, l9, d9);
  return sum + returned + 37;
}

extern "C" JNIEXPORT jlong JNICALL Java_org_modavd_digitalis_testapp_Probe_nativeMixedStack(
    JNIEnv* env, jclass cls, jint i0, jfloat f0, jshort s1, jdouble d1,
    jbyte b2, jfloat f2, jboolean z3, jdouble d3, jlong l4, jfloat f4,
    jint i5, jdouble d5, jshort s6, jfloat f6, jbyte b7, jdouble d7,
    jboolean z8, jfloat f8, jint i9, jdouble d9) {
  jlong sum = i0 + 17LL*static_cast<jlong>(f0*4) +
      2LL*s1 + 18LL*static_cast<jlong>(d1*4) +
      3LL*b2 + 19LL*static_cast<jlong>(f2*4) +
      4LL*z3 + 20LL*static_cast<jlong>(d3*4) +
      5LL*l4 + 21LL*static_cast<jlong>(f4*4) +
      6LL*i5 + 22LL*static_cast<jlong>(d5*4) +
      7LL*s6 + 23LL*static_cast<jlong>(f6*4) +
      8LL*b7 + 24LL*static_cast<jlong>(d7*4) +
      9LL*z8 + 25LL*static_cast<jlong>(f8*4) +
      10LL*i9 + 26LL*static_cast<jlong>(d9*4);
  jmethodID method = Method(env, cls, "cbMixedStack", "(IFSDBFZDJFIDSFBDZFID)J");
  if (!method) return 0;
  jlong returned = env->CallStaticLongMethod(cls, method, i0, f0, s1, d1, b2, f2, z3, d3, l4, f4, i5, d5, s6, f6, b7, d7, z8, f8, i9, d9);
  return sum + returned + 37;
}
extern "C" JNIEXPORT jstring JNICALL Java_org_modavd_digitalis_testapp_Probe_nativeAttach(
    JNIEnv* env, jclass cls) {
  jclass global = static_cast<jclass>(env->NewGlobalRef(cls));
  if (!global) return nullptr;
  std::string statuses;
  std::thread child([&] {
    JNIEnv* other = nullptr;
    jint before = vm->GetEnv(reinterpret_cast<void**>(&other), JNI_VERSION_1_6);
    jint attached = vm->AttachCurrentThread(&other, nullptr);
    jint get = JNI_ERR;
    jint value = -1;
    jint detached = JNI_ERR;
    if (attached == JNI_OK && other) {
      JNIEnv* via_get = nullptr;
      get = vm->GetEnv(reinterpret_cast<void**>(&via_get), JNI_VERSION_1_6);
      if (get == JNI_OK && via_get == other) {
        jmethodID method = Method(other, global, "cbAttach", "(I)I");
        if (method) value = other->CallStaticIntMethod(global, method, 4660);
        if (other->ExceptionCheck()) { other->ExceptionClear(); value = -2; }
      }
      detached = vm->DetachCurrentThread();
    }
    other = nullptr;
    jint after = vm->GetEnv(reinterpret_cast<void**>(&other), JNI_VERSION_1_6);
    char out[160];
    std::snprintf(out, sizeof(out), "%d,%d,%d,%d,%d,%d",
                  before, attached, get, value, detached, after);
    statuses = out;
  });
  child.join();
  env->DeleteGlobalRef(global);
  return env->NewStringUTF(statuses.c_str());
}

extern "C" JNIEXPORT void JNICALL Java_org_modavd_digitalis_testapp_Probe_nativeException(
    JNIEnv* env, jclass cls) {
  jmethodID method = Method(env, cls, "cbThrow", "()V");
  if (!method) return;
  env->CallStaticVoidMethod(cls, method);
  jboolean pending = env->ExceptionCheck();
  jthrowable incoming = env->ExceptionOccurred();
  env->ExceptionClear();
  jclass illegal = env->FindClass("java/lang/IllegalArgumentException");
  bool ok = pending == JNI_TRUE && incoming && illegal && env->IsInstanceOf(incoming, illegal);
  jclass runtime = env->FindClass("java/lang/RuntimeException");
  if (runtime) env->ThrowNew(runtime, ok ? "probe-from-native" : "bad-incoming-exception");
}

namespace {
sigjmp_buf fault_jump;
volatile sig_atomic_t fault_count;
void OnFault(int) {
  fault_count = fault_count + 1;
  siglongjmp(fault_jump, 1);
}
void OnFaultWithInfo(int signal, siginfo_t*, void*) { OnFault(signal); }
__attribute__((noinline)) void ReadAndRecover(const volatile int* address) {
  if (sigsetjmp(fault_jump, 1) == 0) (void)*address;
}
}  // namespace

// In an app SIGSEGV belongs to ART's libsigchain, which passes it on and ignores SA_RESETHAND. So a
// one-shot handler gets every fault of the app's own code, unlike in an ordinary program. For both
// kinds of handler: how often it ran for two faults, and whether it is still installed.
extern "C" JNIEXPORT jstring JNICALL Java_org_modavd_digitalis_testapp_Probe_nativeOneShotFault(
    JNIEnv* env, jclass) {
  const size_t size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  void* hidden = mmap(nullptr, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (hidden == MAP_FAILED) return nullptr;
  std::string result;
  for (int with_info = 1; with_info >= 0; --with_info) {
    struct sigaction action = {}, old = {}, now = {};
    action.sa_flags = static_cast<int>(SA_RESETHAND);
    if (with_info) {
      action.sa_flags |= SA_SIGINFO;
      action.sa_sigaction = OnFaultWithInfo;
    } else {
      action.sa_handler = OnFault;
    }
    fault_count = 0;
    if (sigaction(SIGSEGV, &action, &old) != 0) return nullptr;
    ReadAndRecover(static_cast<const int*>(hidden));
    ReadAndRecover(static_cast<const int*>(hidden));
    const bool queried = sigaction(SIGSEGV, nullptr, &now) == 0;
    sigaction(SIGSEGV, &old, nullptr);
    const bool installed = queried && (with_info ? now.sa_sigaction == OnFaultWithInfo
                                                 : now.sa_handler == OnFault);
    result += std::to_string(fault_count) + "," + std::to_string(installed) + ";";
  }
  munmap(hidden, size);
  return env->NewStringUTF(result.c_str());
}

extern "C" JNIEXPORT jint JNICALL Java_org_modavd_digitalis_testapp_Probe_nativeApp(
    JNIEnv*, jclass, jint x) { return x * 3 + 3; }

