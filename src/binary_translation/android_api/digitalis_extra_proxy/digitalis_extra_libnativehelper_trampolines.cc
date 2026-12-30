/*
 * Copyright (C) 2026 utzcoz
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

// Digitalis-side extra trampolines for libnativehelper JNI-helper symbols the
// upstream proxy leaves as DoBadTrampoline. They take a JNIEnv* first argument,
// so a plain pointer pass-through is WRONG (the guest's JNIEnv has a guest-
// callable function table; the host would call guest function pointers). Each
// trampoline translates the guest JNIEnv to the host JNIEnv via ToHostJNIEnv and
// forwards the remaining (flat, layout-identical under LP64) arguments, mirroring
// native_bridge_support's nativehelper_trampolines.cc.
//
// The host function is reached via `callee` (the proxy dlsym's it from host
// libnativehelper at registration) rather than by name, because this static lib
// is whole_static_lib'd into libberberis_arm64.so, which does not link
// libnativehelper. If host libnativehelper does not export the symbol, callee is
// DoBadThunk and the call still aborts cleanly — verify reachability per symbol.
//
// jniThrowExceptionFmt takes a va_list. The two ABIs lay it out differently, so its
// trampoline builds a host list first (see HostVaList below).

#if defined(__x86_64__)

#include <jni.h>

#include <algorithm>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "berberis/guest_abi/guest_params.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/jni/jni_trampolines.h"
#include "berberis/runtime_primitives/host_code.h"
#include "berberis/proxy_loader/proxy_library_builder.h"

#include "register_extra_trampolines.h"

namespace berberis {
namespace {

// Host signatures (function types) for GuestParamsValues/GuestReturnReference
// and for casting `callee`. JNIEnv* is the translated first argument.
using Sig_ThrowException = int(JNIEnv*, const char*, const char*);
using Sig_ThrowMsg = int(JNIEnv*, const char*);
using Sig_ThrowExceptionFmt = int(JNIEnv*, const char*, const char*, va_list);
using Sig_ThrowIO = int(JNIEnv*, int);
using Sig_ThrowErrno = int(JNIEnv*, const char*, int);
using Sig_LogException = void(JNIEnv*, int, const char*, jthrowable);
using Sig_CreateString = jstring(JNIEnv*, const jchar*, jsize);
using Sig_NioFields = jlong(JNIEnv*, jobject, jint*, jint*, jint*);
using Sig_NioPointer = jlong(JNIEnv*, jobject);
using Sig_NioBaseArray = jarray(JNIEnv*, jobject);
using Sig_NioBaseArrayOffset = jint(JNIEnv*, jobject);
using Sig_RegisterNatives = jint(JNIEnv*, const char*, const JNINativeMethod*, jint);

// HostCode is `const void*`; a function pointer cannot carry the const, so drop
// it before reinterpreting. `callee` is the host libnativehelper function the
// proxy dlsym'd at registration.
template <typename Sig>
Sig* HostFn(HostCode callee) {
  return reinterpret_cast<Sig*>(const_cast<void*>(callee));
}

void DoCustomTrampoline_jniThrowException(HostCode callee, ProcessState* state) {
  auto [guest_env, arg_class, arg_msg] = GuestParamsValues<Sig_ThrowException>(state);
  auto&& [ret] = GuestReturnReference<Sig_ThrowException>(state);
  ret = HostFn<Sig_ThrowException>(callee)(ToHostJNIEnv(guest_env), arg_class, arg_msg);
}

void DoCustomTrampoline_jniThrowNullPointerException(HostCode callee, ProcessState* state) {
  auto [guest_env, arg_msg] = GuestParamsValues<Sig_ThrowMsg>(state);
  auto&& [ret] = GuestReturnReference<Sig_ThrowMsg>(state);
  ret = HostFn<Sig_ThrowMsg>(callee)(ToHostJNIEnv(guest_env), arg_msg);
}

void DoCustomTrampoline_jniThrowRuntimeException(HostCode callee, ProcessState* state) {
  auto [guest_env, arg_msg] = GuestParamsValues<Sig_ThrowMsg>(state);
  auto&& [ret] = GuestReturnReference<Sig_ThrowMsg>(state);
  ret = HostFn<Sig_ThrowMsg>(callee)(ToHostJNIEnv(guest_env), arg_msg);
}

void DoCustomTrampoline_jniThrowIOException(HostCode callee, ProcessState* state) {
  auto [guest_env, arg_errno] = GuestParamsValues<Sig_ThrowIO>(state);
  auto&& [ret] = GuestReturnReference<Sig_ThrowIO>(state);
  ret = HostFn<Sig_ThrowIO>(callee)(ToHostJNIEnv(guest_env), arg_errno);
}

void DoCustomTrampoline_jniThrowErrnoException(HostCode callee, ProcessState* state) {
  auto [guest_env, arg_fn, arg_errno] = GuestParamsValues<Sig_ThrowErrno>(state);
  auto&& [ret] = GuestReturnReference<Sig_ThrowErrno>(state);
  ret = HostFn<Sig_ThrowErrno>(callee)(ToHostJNIEnv(guest_env), arg_fn, arg_errno);
}

void DoCustomTrampoline_jniLogException(HostCode callee, ProcessState* state) {
  auto [guest_env, arg_prio, arg_tag, arg_throwable] = GuestParamsValues<Sig_LogException>(state);
  HostFn<Sig_LogException>(callee)(ToHostJNIEnv(guest_env), arg_prio, arg_tag, arg_throwable);
}

void DoCustomTrampoline_jniCreateString(HostCode callee, ProcessState* state) {
  auto [guest_env, arg_chars, arg_len] = GuestParamsValues<Sig_CreateString>(state);
  auto&& [ret] = GuestReturnReference<Sig_CreateString>(state);
  ret = HostFn<Sig_CreateString>(callee)(ToHostJNIEnv(guest_env), arg_chars, arg_len);
}

// jniGetNioBuffer* take a java.nio.Buffer and write its position/limit/etc. The
// out-parameters and the jobject pass through verbatim (guest memory is host-
// addressable in the proxied call); only the JNIEnv* needs translation.
void DoCustomTrampoline_jniGetNioBufferFields(HostCode callee, ProcessState* state) {
  auto [guest_env, arg_buf, arg_pos, arg_limit, arg_shift] =
      GuestParamsValues<Sig_NioFields>(state);
  auto&& [ret] = GuestReturnReference<Sig_NioFields>(state);
  ret = HostFn<Sig_NioFields>(callee)(
      ToHostJNIEnv(guest_env), arg_buf, arg_pos, arg_limit, arg_shift);
}

void DoCustomTrampoline_jniGetNioBufferPointer(HostCode callee, ProcessState* state) {
  auto [guest_env, arg_buf] = GuestParamsValues<Sig_NioPointer>(state);
  auto&& [ret] = GuestReturnReference<Sig_NioPointer>(state);
  ret = HostFn<Sig_NioPointer>(callee)(ToHostJNIEnv(guest_env), arg_buf);
}

void DoCustomTrampoline_jniGetNioBufferBaseArray(HostCode callee, ProcessState* state) {
  auto [guest_env, arg_buf] = GuestParamsValues<Sig_NioBaseArray>(state);
  auto&& [ret] = GuestReturnReference<Sig_NioBaseArray>(state);
  ret = HostFn<Sig_NioBaseArray>(callee)(ToHostJNIEnv(guest_env), arg_buf);
}

void DoCustomTrampoline_jniGetNioBufferBaseArrayOffset(HostCode callee, ProcessState* state) {
  auto [guest_env, arg_buf] = GuestParamsValues<Sig_NioBaseArrayOffset>(state);
  auto&& [ret] = GuestReturnReference<Sig_NioBaseArrayOffset>(state);
  ret = HostFn<Sig_NioBaseArrayOffset>(callee)(ToHostJNIEnv(guest_env), arg_buf);
}

// jniRegisterNativeMethods does FindClass(className) then env->RegisterNatives.
// className passes through verbatim; the JNINativeMethod array passes through
// verbatim too (identical 3-pointer LP64 layout) — the guest function pointers
// it carries are NOT wrapped here, exactly as the native bridge's own
// JNIEnv::RegisterNatives trampoline leaves them: the ART native-bridge layer
// recognizes guest native fnPtrs and routes their later invocation through the
// translator. Only the JNIEnv* needs translation.
void DoCustomTrampoline_jniRegisterNativeMethods(HostCode callee, ProcessState* state) {
  auto [guest_env, arg_class, arg_methods, arg_num] = GuestParamsValues<Sig_RegisterNatives>(state);
  auto&& [ret] = GuestReturnReference<Sig_RegisterNatives>(state);
  ret = HostFn<Sig_RegisterNatives>(callee)(
      ToHostJNIEnv(guest_env), arg_class, arg_methods, arg_num);
}

// The va_list of AAPCS64. The caller passes its address.
struct GuestVaList {
  GuestAddr stack;   // next argument on the stack
  GuestAddr gr_top;  // end of the saved general registers
  GuestAddr vr_top;  // end of the saved vector registers
  int32_t gr_offs;   // from gr_top to the next one, not negative if none is left
  int32_t vr_offs;   // the same for vr_top
};
static_assert(sizeof(GuestVaList) == 32);

// The arguments of a guest va_list as a va_list of the x86-64 ABI, for a printf format.
//
// Both ABIs keep integers and floating point values in register save areas of their own and
// take what did not fit there from the stack, in the order of the arguments and in slots of
// the same size. So the registers that the guest has left become the last ones of the host's
// save area, and the host goes on with the guest's own stack.
//
// The host has room for six general registers, the guest for eight. More than six are only
// left if the variadic function has fewer than two named arguments. Then the rest is put in
// front of a copy of the stack. (That order would be wrong only for a ninth floating point
// value ahead of the seventh integer.)
class HostVaList {
 public:
  HostVaList(const GuestVaList& guest, const char* format) {
    const size_t general =
        guest.gr_offs < 0 ? std::min<size_t>(-guest.gr_offs / 8, kGuestRegisters) : 0;
    const size_t vectors =
        guest.vr_offs < 0 ? std::min<size_t>(-guest.vr_offs / 16, kGuestRegisters) : 0;
    const size_t in_area = std::min(general, kHostGeneral);
    const uint64_t* saved = ToHostAddr<const uint64_t>(guest.gr_top - general * 8);
    memcpy(area_.general + kHostGeneral - in_area, saved, in_area * 8);
    memcpy(area_.vectors + kGuestRegisters - vectors,
           ToHostAddr<const void>(guest.vr_top - vectors * 16),
           vectors * 16);
    list_[0].gp_offset = static_cast<unsigned>((kHostGeneral - in_area) * 8);
    list_[0].fp_offset =
        static_cast<unsigned>(offsetof(SaveArea, vectors) + (kGuestRegisters - vectors) * 16);
    list_[0].reg_save_area = &area_;
    list_[0].overflow_arg_area = ToHostAddr<void>(guest.stack);
    if (general <= kHostGeneral) {
      return;
    }
    // Each conversion takes one value at most, and so does each '*'.
    const size_t values = std::count_if(
        format, format + strlen(format), [](char c) { return c == '%' || c == '*'; });
    if (values <= kHostGeneral) {
      return;  // The seventh integer is never read.
    }
    // At most this much is on the stack: all values are integers, or all are long doubles.
    const size_t words = std::max(values - std::min(values, general),
                                  2 * (values - std::min(values, vectors)));
    // The copy keeps the alignment of the stack: a long double is aligned to 16 bytes.
    const size_t rest = general - kHostGeneral;
    const size_t padding = (guest.stack / 8 + rest) % 2;
    stack_.resize(padding + rest + words);
    uint64_t* copy = stack_.data() + padding;
    memcpy(copy, saved + kHostGeneral, rest * 8);
    memcpy(copy + rest, ToHostAddr<const void>(guest.stack), words * 8);
    list_[0].overflow_arg_area = copy;
  }

  HostVaList(const HostVaList&) = delete;
  HostVaList& operator=(const HostVaList&) = delete;

  va_list& get() { return list_; }

 private:
  static constexpr size_t kGuestRegisters = 8;  // of each kind; the host has eight vectors too
  static constexpr size_t kHostGeneral = 6;

  struct SaveArea {
    uint64_t general[kHostGeneral];
    __uint128_t vectors[kGuestRegisters];
  };
  static_assert(offsetof(SaveArea, vectors) == 48 && sizeof(SaveArea) == 176);

  SaveArea area_{};
  std::vector<uint64_t> stack_;
  va_list list_;
};

// The library formats the text with vsnprintf and throws. If the class is missing or the throw
// fails, it returns -1 and leaves the exception of that failure pending. The variadic form in
// JNIHelp.h is an inline function in the caller.
void DoCustomTrampoline_jniThrowExceptionFmt(HostCode callee, ProcessState* state) {
  auto [guest_env, arg_class, arg_fmt, arg_args] = GuestParamsValues<Sig_ThrowExceptionFmt>(state);
  auto&& [ret] = GuestReturnReference<Sig_ThrowExceptionFmt>(state);
  HostVaList host_args(*ToHostAddr<const GuestVaList>(ToGuestAddr(arg_args)), arg_fmt);
  ret = HostFn<Sig_ThrowExceptionFmt>(callee)(
      ToHostJNIEnv(guest_env), arg_class, arg_fmt, host_args.get());
}

const KnownTrampoline kDigitalisExtraLibnativehelperTrampolines[] = {
    {"jniThrowException", DoCustomTrampoline_jniThrowException, nullptr},
    {"jniThrowExceptionFmt", DoCustomTrampoline_jniThrowExceptionFmt, nullptr},
    {"jniThrowNullPointerException", DoCustomTrampoline_jniThrowNullPointerException, nullptr},
    {"jniThrowRuntimeException", DoCustomTrampoline_jniThrowRuntimeException, nullptr},
    {"jniThrowIOException", DoCustomTrampoline_jniThrowIOException, nullptr},
    {"jniThrowErrnoException", DoCustomTrampoline_jniThrowErrnoException, nullptr},
    {"jniLogException", DoCustomTrampoline_jniLogException, nullptr},
    {"jniCreateString", DoCustomTrampoline_jniCreateString, nullptr},
    {"jniGetNioBufferFields", DoCustomTrampoline_jniGetNioBufferFields, nullptr},
    {"jniGetNioBufferPointer", DoCustomTrampoline_jniGetNioBufferPointer, nullptr},
    {"jniGetNioBufferBaseArray", DoCustomTrampoline_jniGetNioBufferBaseArray, nullptr},
    {"jniGetNioBufferBaseArrayOffset", DoCustomTrampoline_jniGetNioBufferBaseArrayOffset, nullptr},
    {"jniRegisterNativeMethods", DoCustomTrampoline_jniRegisterNativeMethods, nullptr},
};

REGISTER_DIGITALIS_EXTRA_TRAMPOLINES("libnativehelper.so",
                                     kDigitalisExtraLibnativehelperTrampolines)

}  // namespace
}  // namespace berberis

#endif  // defined(__x86_64__)
