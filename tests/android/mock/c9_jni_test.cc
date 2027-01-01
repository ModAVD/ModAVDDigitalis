// SPDX-License-Identifier: Apache-2.0
// Local mock JNI runtime; public guest calls enter the original JNI wrappers.
// No real JVM, login, platform service, protection or exceptional foreign state.
#include "digitalis_ci_c9_common.h"
#include <jni.h>
#include <jvmti.h>
#include "berberis/guest_abi/function_wrappers.h"
#include "berberis/guest_abi/guest_params.h"
#include "berberis/jni/jni_trampolines.h"
#include "berberis/proxy_loader/proxy_library_builder.h"
#include "berberis/test_utils/guest_exec_region.h"
#include "berberis/native_bridge/jmethod_shorty.h"

namespace berberis::c9 {
namespace jni {
JNINativeInterface table{};
JNIInvokeInterface vm_table{};
JNIEnv host_env[2]{};
JavaVM host_vm{};
JNIEnv* guest_env[2]{};
JavaVM* guest_vm = nullptr;
Values values;
Words observed, shorty_observed, extra_actual, extra_expected;
uint64_t calls;
std::string shorty;
jmethodID expected_mid;
alignas(16) std::array<jvalue, 48> java_args{};
size_t java_count;
bool direct_array, locale_probe;
jclass locale_class;
jmethodID locale_mid;
bool copy_output;
jboolean* copy_ptr;
int vector_id;

template<typename R> R Result() {
  if constexpr (std::is_void_v<R>) return;
  else if constexpr (std::is_same_v<R, jboolean>) return static_cast<jboolean>(vector_id);
  else if constexpr (std::is_same_v<R, jobjectRefType>) return vector_id ? JNIGlobalRefType : JNILocalRefType;
  else return values.Get<R>(20);
}
template <typename... A> void Begin(uint64_t id, JNIEnv* env, A... args) {
  ++calls;
  observed.push_back(id);
  observed.push_back(Bits(env));
  (observed.push_back(Semantic(args)), ...);
}
template<typename... A> Words Expect(uint64_t id, A... args) {
  return {id, Bits(&host_env[vector_id]), Semantic(args)...};
}
template <typename R, typename... A> R Ordinary(uint64_t id, JNIEnv* env, A... args) {
  Begin(id, env, args...);
  return Result<R>();
}
template<typename T> T Argument(unsigned index) {
  if constexpr (std::is_same_v<T, jboolean>) return static_cast<jboolean>(vector_id);
  else return values.Get<T>(index);
}
inline jsize Count(unsigned index) { return static_cast<jsize>(2 + index + vector_id); }
void Reset(int vector) {
  vector_id = vector;
  values.Reset(vector);
  observed.clear();
  shorty_observed.clear();
  extra_actual.clear();
  extra_expected.clear();
  calls = 0;
  shorty.clear();
  expected_mid = nullptr;
  java_count = 0;
  direct_array = false;
  locale_probe = false;
  copy_output = false;
  copy_ptr = nullptr;
}
template<typename R>
void Finish(const char* key, Frame& frame, bool invoked, Words expected, uint64_t result) {
  Words e{1,1,result};
  Append(e, Frame::ExpectedEntry());
  Append(e, expected);
  Append(e, extra_expected);
  if (copy_output) e.push_back(static_cast<uint64_t>(vector_id));
  Words a{static_cast<uint64_t>(invoked), calls, frame.Result<R>()};
  Append(a, frame.entry);
  Append(a, observed);
  Append(a, extra_actual);
  if(copy_output) a.push_back(*copy_ptr);
  Receipt(key, vector_id, e, a);
}

// Normal Java calls: independent fixture shorty and public JNI jvalue fields.
void MakeJavaArgs(char ret, int vector) {
  shorty = ret;
  shorty += "ZBCSIJFDL";
  if (vector) shorty += "JDJDJDJDJDJDJDJD";
  java_count = shorty.size() - 1;
  ASSERT_LE(java_count, java_args.size());
  java_args.fill({});
  for(size_t i=0;i<java_count;++i) {
    auto& a = java_args[i];
    unsigned slot = static_cast<unsigned>(i);
    switch(shorty[i+1]) {
      case 'Z': a.z = static_cast<jboolean>(vector); break;
      case 'B': a.b = Argument<jbyte>(slot); break;
      case 'C': a.c = Argument<jchar>(slot); break;
      case 'S': a.s = Argument<jshort>(slot); break;
      case 'I': a.i = Argument<jint>(slot); break;
      case 'J': a.j = Argument<jlong>(slot); break;
      case 'F': a.f = Argument<jfloat>(slot); break;
      case 'D': a.d = Argument<jdouble>(slot); break;
      case 'L': a.l = Argument<jobject>(slot); break;
      default: FAIL() << "Unknown fixture type";
    }
  }
}
template <typename F> void ForJava(F&& fn, const jvalue* args) {
  for(size_t i=0;i<java_count;++i) {
    const auto& a = args[i];
    switch(shorty[i+1]) {
      case 'Z': fn(a.z); break; case 'B': fn(a.b); break;
      case 'C': fn(a.c); break; case 'S': fn(a.s); break;
      case 'I': fn(a.i); break; case 'J': fn(a.j); break;
      case 'F': fn(a.f); break; case 'D': fn(a.d); break;
      case 'L': fn(a.l); break;
      default: ADD_FAILURE() << "Unknown fixture type"; return;
    }
  }
}
Words JavaWords(const jvalue* args) {
  Words w;
  ForJava([&](auto arg) { w.push_back(Semantic(arg)); }, args);
  return w;
}
template <typename T> auto Promote(T val) {
  if constexpr (std::is_same_v<T, float>) return static_cast<double>(val);
  else if constexpr (std::is_integral_v<T> && sizeof(T) < 4) return static_cast<int32_t>(val);
  else return val;
}
struct VaList {
  void* stack;
  void* gr_top;
  void* vr_top;
  int32_t gr_offs;
  int32_t vr_offs;
};
static_assert(sizeof(VaList)==32);
static_assert(offsetof(VaList, gr_offs)==24);
struct VaFixture {
  alignas(16) std::array<uint64_t,8> gp{};
  alignas(16) std::array<std::array<uint64_t,2>,8> fp{};
  alignas(16) std::array<uint64_t,48> stack{};
  VaList va{};
  explicit VaFixture(size_t fixed) {
    size_t g=fixed, f=0, s=0;
    ForJava([&](auto value) {
      auto promoted = Promote(value);
      if constexpr (std::is_floating_point_v<decltype(promoted)>) {
        if(f<8) fp[f++][0]=Bits(promoted);
        else stack[s++]=Bits(promoted);
      } else {
        if(g<8) gp[g++]=Bits(promoted);
        else stack[s++]=Bits(promoted);
      }
    }, java_args.data());
    va={stack.data(), gp.data()+8, fp.data()+8,
        -static_cast<int32_t>((8-fixed)*8), -8*16};
  }
};
template <typename R, typename... A>
R MethodTarget(uint64_t id, JNIEnv* env, const jvalue* args, A... fixed) {
  Begin(id,env,fixed...);
  observed.push_back(args!=nullptr);
  // A variant must keep the original argument-array address. The generated
  // variadic and V variants must instead deliver their converted values.
  if(direct_array) observed.push_back(Bits(args));
  if(args) Append(observed,java_count ? JavaWords(args) : Words{});
  return Result<R>();
}

// Actual RegisterNatives host accepts a single owned native-method record,
// then uses the bridge's real public callback wrapper to call the guest.
alignas(16) std::array<uint64_t,32> native_words{};
JNINativeMethod native_method{};
GuestAddr native_pc;
constexpr char kNativeName[] = "fixtureNative";
constexpr char kNativeSignature[] = "(ZBCSIJFDLjava/lang/Object;IJFDFDFDFD)J";
constexpr char kNativeShorty[] = "JZBCSIJFDLIJFDFDFDFD";
// Stores ordinary incoming registers and spilled arguments into the local
// jobject receipt passed by the mock JVM. The guest computes its own return.
GuestAddr NativeRecorder() {
  uint32_t code[27]{};
  size_t n=0, word=0;
  auto str=[&](uint32_t r) { code[n++]=0xf9000020u | (static_cast<uint32_t>(word++)<<10) | r; };
  str(0);                         // guest JNIEnv
  for(uint32_t r=2;r<8;++r) str(r); // Z/B/C/S/I/J
  for(uint32_t r=0;r<8;++r)        // v0..v7 (typed low width checked independently)
    code[n++]=0xfd000020u | (static_cast<uint32_t>(word++)<<10) | r;
  for(uint32_t offset=0;offset<5;++offset) {
    code[n++]=0xf94003e9u | (offset<<10); // regular ldr x9,[sp,#offset*8]
    str(9);
  }
  code[n++]=0xd28cf120u; // movz x0,#0x6789
  code[n++]=0xd65f03c0u;
  // 7 + 8 + 10 + 2 = 27; use the complete fixed instruction array.
  return MakeGuestExecRegion(code);
}
using NativeFn = jlong(*)(JNIEnv*,jobject,jboolean,jbyte,jchar,jshort,jint,jlong,jfloat,jdouble,
                          jobject,jint,jlong,jfloat,jdouble,jfloat,jdouble,jfloat,jdouble,jfloat,jdouble);

Words NativeExpected() {
  Words w{Bits(guest_env[vector_id]), Bits(Argument<jboolean>(0)), Bits(Argument<jbyte>(1)),
          Bits(Argument<jchar>(2)), Bits(Argument<jshort>(3)), Bits(Argument<jint>(4)),
          Bits(Argument<jlong>(5))};
  for(unsigned i=0;i<8;++i) {
    if(i%2==0) w.push_back(Bits(Argument<jfloat>(6+i)));
    else w.push_back(Bits(Argument<jdouble>(6+i)));
  }
  Append(w,{Bits(Argument<jobject>(17)),Bits(Argument<jint>(18)),Bits(Argument<jlong>(19)),
            Bits(Argument<jfloat>(14)),Bits(Argument<jdouble>(15))});
  w.push_back(0x6789);
  return w;
}
void InvokeNative(JNIEnv* env, const JNINativeMethod* methods, jint count) {
  if(methods!=&native_method || count!=1 ||
      methods->fnPtr!=reinterpret_cast<void*>(native_pc) ||
      std::strcmp(methods->name,kNativeName) || std::strcmp(methods->signature,kNativeSignature)) {
    ADD_FAILURE() << "Wrong owned native registration";
    return;
  }
  native_words.fill(0);
  HostCode code=WrapGuestJNIFunction(native_pc,kNativeShorty,kNativeName,true);
  ASSERT_NE(code,nullptr);
  auto fn=reinterpret_cast<NativeFn>(const_cast<void*>(code));
  auto result=fn(env,reinterpret_cast<jobject>(native_words.data()),
        Argument<jboolean>(0),Argument<jbyte>(1),Argument<jchar>(2),Argument<jshort>(3),
        Argument<jint>(4),Argument<jlong>(5),Argument<jfloat>(6),Argument<jdouble>(7),
        Argument<jobject>(17),Argument<jint>(18),Argument<jlong>(19),
        Argument<jfloat>(8),Argument<jdouble>(9),Argument<jfloat>(10),Argument<jdouble>(11),
        Argument<jfloat>(12),Argument<jdouble>(13),Argument<jfloat>(14),Argument<jdouble>(15));
  // Only public-width bits are defined in the stored narrow registers.
  native_words[1]&=0xff; native_words[2]&=0xff; native_words[3]&=0xffff;
  native_words[4]&=0xffff; native_words[5]&=0xffffffff;
  for(size_t i=7;i<15;i+=2) native_words[i]&=0xffffffff;
  native_words[16]&=0xffffffff; native_words[18]&=0xffffffff;
  extra_actual.assign(native_words.begin(),native_words.begin()+20);
  extra_actual.push_back(Bits(result));
}

jint VmDestroy(JavaVM* vm) { ++calls; observed={0x103,Bits(vm)}; return vector_id?JNI_ERR:JNI_OK; }
jint VmDetach(JavaVM* vm) { ++calls; observed={0x105,Bits(vm)}; return vector_id?JNI_ERR:JNI_OK; }
jint VmAttach(JavaVM* vm,JNIEnv** env,void* args) {
  ++calls; observed={0x104,Bits(vm),env!=nullptr,Bits(args)};
  if(env) { *env=&host_env[vector_id]; }
  return JNI_OK;
}
jint VmDaemon(JavaVM* vm,JNIEnv** env,void* args) {
  ++calls; observed={0x107,Bits(vm),env!=nullptr,Bits(args)};
  if(env) { *env=&host_env[vector_id]; }
  return JNI_OK;
}
jvmtiEnv ti_env{};
jint VmGetEnv(JavaVM* vm,void** env,jint version) {
  ++calls; observed={0x106,Bits(vm),env!=nullptr,Semantic(version)};
  if(env && version==JVMTI_VERSION_1_2) { *env=&ti_env; return JNI_OK; }
  if(env) { *env=&host_env[vector_id]; }
  return JNI_OK;
}

static_assert(std::is_same_v<decltype(&VmDestroy),decltype(vm_table.DestroyJavaVM)>);
static_assert(std::is_same_v<decltype(&VmAttach),decltype(vm_table.AttachCurrentThread)>);
static_assert(std::is_same_v<decltype(&VmDetach),decltype(vm_table.DetachCurrentThread)>);
static_assert(std::is_same_v<decltype(&VmGetEnv),decltype(vm_table.GetEnv)>);
static_assert(std::is_same_v<decltype(&VmDaemon),decltype(vm_table.AttachCurrentThreadAsDaemon)>);
static_assert(offsetof(JNIInvokeInterface,DestroyJavaVM)==3*sizeof(void*));
static_assert(offsetof(JNIInvokeInterface,AttachCurrentThread)==4*sizeof(void*));
static_assert(offsetof(JNIInvokeInterface,DetachCurrentThread)==5*sizeof(void*));
static_assert(offsetof(JNIInvokeInterface,GetEnv)==6*sizeof(void*));
static_assert(offsetof(JNIInvokeInterface,AttachCurrentThreadAsDaemon)==7*sizeof(void*));
// @FAKES@
void Init() {
  InitBerberis();
  // @TABLE@
  vm_table.DestroyJavaVM=VmDestroy;
  vm_table.AttachCurrentThread=VmAttach;
  vm_table.DetachCurrentThread=VmDetach;
  vm_table.GetEnv=VmGetEnv;
  vm_table.AttachCurrentThreadAsDaemon=VmDaemon;
  host_vm.functions=&vm_table;
  for(size_t i=0;i<2;++i) {
    host_env[i].functions=&table;
    guest_env[i]=reinterpret_cast<JNIEnv*>(ToGuestAddr(ToGuestJNIEnv(&host_env[i])));
    ASSERT_NE(guest_env[i],&host_env[i]);
    ASSERT_NE(guest_env[i],nullptr);
  }
  guest_vm=reinterpret_cast<JavaVM*>(ToGuestAddr(ToGuestJavaVM(&host_vm)));
  ASSERT_NE(guest_vm,&host_vm);
  ASSERT_NE(guest_vm,nullptr);
}

// Structures with callbacks that a JVMTI agent may pass as null, or shorter than
// the host's. Part of the GetEnv case, which is how an agent gets its jvmtiEnv.
jvmtiInterface_1_ ti_table{};
Words ti_seen;
jvmtiError JNICALL TiSetEventCallbacks(jvmtiEnv* env,const jvmtiEventCallbacks* cb,jint size) {
  ti_seen={Bits(env),cb!=nullptr,Semantic(size),cb?Bits(cb->VMInit):0,cb?Bits(cb->VMDeath):0};
  return JVMTI_ERROR_NONE;
}
jvmtiError JNICALL TiFollowReferences(jvmtiEnv* env,jint filter,jclass klass,jobject initial,
                                      const jvmtiHeapCallbacks* cb,const void* data) {
  ti_seen={Bits(env),Semantic(filter),Bits(klass),Bits(initial),cb!=nullptr,Bits(data)};
  return cb?JVMTI_ERROR_NONE:JVMTI_ERROR_NULL_POINTER;
}
jvmtiError JNICALL TiIterateThroughHeap(jvmtiEnv* env,jint filter,jclass klass,
                                        const jvmtiHeapCallbacks* cb,const void* data) {
  ti_seen={Bits(env),Semantic(filter),Bits(klass),cb!=nullptr,Bits(data)};
  return cb?JVMTI_ERROR_NONE:JVMTI_ERROR_NULL_POINTER;
}
// The first word tells it from the function above, which is wrapped on its own.
jvmtiError JNICALL TiIterateThroughHeapExt(jvmtiEnv* env,jint filter,jclass klass,
                                           const jvmtiHeapCallbacks* cb,const void* data) {
  ti_seen={0xe,Bits(env),Semantic(filter),Bits(klass),cb!=nullptr,Bits(data)};
  return cb?JVMTI_ERROR_NONE:JVMTI_ERROR_NULL_POINTER;
}
jvmtiExtensionFunctionInfo ti_extension{};
jvmtiError JNICALL TiGetExtensionFunctions(jvmtiEnv*,jint* count,jvmtiExtensionFunctionInfo** list) {
  *count=1; *list=&ti_extension;
  return JVMTI_ERROR_NONE;
}
void CheckJvmtiCallbacks() {
  ti_extension.func=std::bit_cast<jvmtiExtensionFunction>(&TiIterateThroughHeapExt);
  ti_extension.id=const_cast<char*>("com.android.art.heap.iterate_through_heap_ext");
  ti_table.GetExtensionFunctions=&TiGetExtensionFunctions;
  ti_table.SetEventCallbacks=&TiSetEventCallbacks;
  ti_table.FollowReferences=&TiFollowReferences;
  ti_table.IterateThroughHeap=&TiIterateThroughHeap;
  ti_env.functions=&ti_table;
  void* env=nullptr;
  Frame get; get.Put(guest_vm); get.Put(&env); get.Put(static_cast<jint>(JVMTI_VERSION_1_2));
  ASSERT_TRUE(get.Invoke(Bits(guest_vm->functions->GetEnv)));
  ASSERT_EQ(env,&ti_env);

  auto set=[&](const void* callbacks,jint size) {
    Frame f; f.Put(env); f.Put(callbacks); f.Put(size);
    EXPECT_TRUE(f.Invoke(Bits(ti_table.SetEventCallbacks)));
    EXPECT_EQ(f.Result<jvmtiError>(),Bits(JVMTI_ERROR_NONE));
  };
  set(nullptr,0);
  EXPECT_EQ(ti_seen,(Words{Bits(env),0,0,0,0}));
  // One callback, and then something that is not one.
  constexpr jint kOneCallback=sizeof(void*);
  uint32_t code[]={0xd65f03c0};  // ret
  const uint64_t table_of_one[]={MakeGuestExecRegion(code),0x5a5a5a5a5a5a5a5a};
  set(table_of_one,kOneCallback);
  ASSERT_EQ(ti_seen.size(),5u);
  EXPECT_NE(ti_seen[3],0u);
  EXPECT_EQ(ti_seen,(Words{Bits(env),1,Semantic(kOneCallback),ti_seen[3],0}));

  auto klass=Argument<jclass>(1); auto object=Argument<jobject>(2); auto data=Argument<void*>(3);
  Frame follow; follow.Put(env); follow.Put(static_cast<jint>(4)); follow.Put(klass);
  follow.Put(object); follow.Put(static_cast<void*>(nullptr)); follow.Put(data);
  EXPECT_TRUE(follow.Invoke(Bits(ti_table.FollowReferences)));
  EXPECT_EQ(ti_seen,(Words{Bits(env),4,Bits(klass),Bits(object),0,Bits(data)}));
  EXPECT_EQ(follow.Result<jvmtiError>(),Bits(JVMTI_ERROR_NULL_POINTER));
  Frame heap; heap.Put(env); heap.Put(static_cast<jint>(4)); heap.Put(klass);
  heap.Put(static_cast<void*>(nullptr)); heap.Put(data);
  EXPECT_TRUE(heap.Invoke(Bits(ti_table.IterateThroughHeap)));
  EXPECT_EQ(ti_seen,(Words{Bits(env),4,Bits(klass),0,Bits(data)}));
  EXPECT_EQ(heap.Result<jvmtiError>(),Bits(JVMTI_ERROR_NULL_POINTER));

  // The extension function becomes callable when the agent asks for the list.
  jint count=0; jvmtiExtensionFunctionInfo* list=nullptr;
  Frame extensions; extensions.Put(env); extensions.Put(&count); extensions.Put(&list);
  ASSERT_TRUE(extensions.Invoke(Bits(ti_table.GetExtensionFunctions)));
  ASSERT_EQ(count,1); ASSERT_EQ(list,&ti_extension);
  Frame ext; ext.Put(env); ext.Put(static_cast<jint>(4)); ext.Put(klass);
  ext.Put(static_cast<void*>(nullptr)); ext.Put(data);
  EXPECT_TRUE(ext.Invoke(Bits(list->func)));
  EXPECT_EQ(ti_seen,(Words{0xe,Bits(env),4,Bits(klass),0,Bits(data)}));
  EXPECT_EQ(ext.Result<jvmtiError>(),Bits(JVMTI_ERROR_NULL_POINTER));
}

// @TESTS@
// @D12@
} // namespace jni
} // namespace berberis::c9

namespace berberis {
// Host runtime metadata provider: only the owned ordinary fixture method
// has a shorty. Real product JNI conversion consumes this public metadata.
const char* GetJMethodShorty(JNIEnv* env,jmethodID mid) {
  using namespace c9::jni;
  shorty_observed={c9::Bits(env),c9::Bits(mid)};
  if(env!=&host_env[vector_id] || mid!=expected_mid) {
    ADD_FAILURE() << "Wrong local JNI method metadata request";
  }
  return shorty.c_str();
}
} // namespace berberis
