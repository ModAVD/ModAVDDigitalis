// SPDX-License-Identifier: Apache-2.0
// Included inside berberis::c9::jni::extra by extra_forwards.py. All host functions,
// buffers and objects are local. Nothing here talks to a real JVM or service.
template<typename... A> Words FlatWords(uint64_t id, A... args) { return {id, Semantic(args)...}; }
template<typename R, typename... A> R Flat(uint64_t id, A... args) {
  ++calls;
  observed=FlatWords(id, args...);
  return Result<R>();
}

// The library's jniThrowExceptionFmt takes a va_list: the variadic form in the header
// is an inline function that passes one on. AAPCS64 hands this structure over by
// address. The case compares what the app sees after the call: the result and the
// pending exception. Which JNI functions the wrapper uses for that is its own matter,
// so this JVM supports ThrowNew as well as the constructor and Throw.
struct Exception { bool pending; std::string type, text; };
enum class Jvm { kWorks, kNoClass, kNoMemory };
constexpr char kNoClass[]="java/lang/NoClassDefFoundError", kNoMemory[]="java/lang/OutOfMemoryError";
Jvm jvm;
Exception current, built;
bool right_env;
void See(JNIEnv* env) { right_env=right_env && env==&host_env[vector_id]; }
jboolean JvmExceptionCheck(JNIEnv* env) { See(env); return current.pending; }
jthrowable JvmExceptionOccurred(JNIEnv* env) {
  See(env);
  return current.pending ? Argument<jthrowable>(10) : nullptr;
}
void JvmExceptionClear(JNIEnv* env) { See(env); current={}; }
// JNI allows no lookup while an exception is pending. Here it fails and the old one stays.
jclass JvmFindClass(JNIEnv* env, const char* name) {
  See(env);
  if(current.pending) return nullptr;
  if(jvm==Jvm::kNoClass) { current={true, kNoClass, name}; return nullptr; }
  built.type=name;
  return Argument<jclass>(11);
}
jstring JvmNewStringUTF(JNIEnv* env, const char* text) {
  See(env);
  built.text=text;
  return Argument<jstring>(12);
}
jmethodID JvmGetMethodID(JNIEnv* env, jclass type, const char* name, const char* signature) {
  See(env);
  const bool known=type==Argument<jclass>(11) && !std::strcmp(name, "<init>") &&
                   !std::strcmp(signature, "(Ljava/lang/String;)V");
  return known ? Argument<jmethodID>(13) : nullptr;
}
jobject JvmNewObjectV(JNIEnv* env, jclass type, jmethodID method, va_list args) {
  See(env);
  const bool known=type==Argument<jclass>(11) && method==Argument<jmethodID>(13) &&
                   va_arg(args, jstring)==Argument<jstring>(12);
  return known ? Argument<jobject>(14) : nullptr;
}
jint ThrowBuilt(bool known) {
  if(!known) return JNI_ERR;
  if(jvm==Jvm::kNoMemory) { current={true, kNoMemory, ""}; return JNI_ERR; }
  current={true, built.type, built.text};
  return JNI_OK;
}
jint JvmThrow(JNIEnv* env, jthrowable object) {
  See(env);
  return ThrowBuilt(object==static_cast<jthrowable>(Argument<jobject>(14)));
}
jint JvmThrowNew(JNIEnv* env, jclass type, const char* text) {
  See(env);
  built.text=text ? text : "";
  return ThrowBuilt(type==Argument<jclass>(11));
}
// The host library's function, for a wrapper that forwards the call. It does what
// libnativehelper/JNIHelp.c does.
int HostThrowFmt(JNIEnv* env, const char* type, const char* format, va_list args) {
  char text[512];
  std::vsnprintf(text, sizeof(text), format, args);
  env->ExceptionClear();
  const jclass found=env->FindClass(type);
  if(!found) return -1;  // The exception of the lookup stays pending.
  return env->ThrowNew(found, text)==JNI_OK ? 0 : -1;
}
// The list that a variadic function passes on: the integers after its named arguments are
// in the saved registers up to x7, eight doubles in the vector registers, the others on the
// stack.
struct GuestList {
  alignas(16) std::array<uint64_t, 8> saved{};
  alignas(16) std::array<uint64_t, 16> vectors{};
  alignas(16) std::array<uint64_t, 8> stack{};
  size_t general, floating=0, spilled=0;
  VaList va;
  explicit GuestList(size_t named)
      : general(named), va{stack.data(), saved.data()+saved.size(), vectors.data()+vectors.size(),
                           -static_cast<int32_t>((8-named)*8), -8*16} {}
  template<typename T> void Put(T value) {
    if constexpr (std::is_floating_point_v<T>) {
      if(floating<8) vectors[2*floating++]=Bits(value);
      else stack.at(spilled++)=Bits(value);
    } else if(general<saved.size()) saved[general++]=Bits(value);
    else stack.at(spilled++)=Bits(value);
  }
};
// One call. The words are the environment, whether an exception is pending, its type,
// its text and the result. A wrong text only shows as 0, so that a receipt has no
// addresses; the text itself is in the failure message.
template<size_t kNamed=3, typename... A>
void CheckThrow(TrampolineFunc call, Jvm state, Words& e, Words& a, const char* format, A... args) {
  char text[512];
  std::snprintf(text, sizeof(text), format, args...);
  const auto type=Argument<const char*>(1);
  Exception wanted{true, type, text};
  if(state==Jvm::kNoClass) wanted={true, kNoClass, type};
  if(state==Jvm::kNoMemory) wanted={true, kNoMemory, ""};
  jvm=state;
  right_env=true;
  built={};
  current={};
  // An exception that is pending already has to make way for the new one.
  if(vector_id) current={true, "java/lang/Error", "older"};
  GuestList list(kNamed);
  (list.Put(args), ...);
  Frame frame;
  frame.Put(guest_env[vector_id]); frame.Put(type); frame.Put(format); frame.Put(&list.va);
  call(AsHostCode(&HostThrowFmt), &frame.state);
  Append(e, {1, 1, 1, 1, Bits(state==Jvm::kWorks ? 0 : -1)});
  Append(a, {right_env, current.pending, current.type==wanted.type, current.text==wanted.text,
             frame.Result<int>()});
  EXPECT_EQ(current.text, wanted.text) << format;
}
TEST(DISABLED_DigitalisC9Jni, extra_jniThrowExceptionFmt) {
  Init();
  table.ExceptionCheck=&JvmExceptionCheck;
  table.ExceptionOccurred=&JvmExceptionOccurred;
  table.ExceptionClear=&JvmExceptionClear;
  table.FindClass=&JvmFindClass;
  table.NewStringUTF=&JvmNewStringUTF;
  table.GetMethodID=&JvmGetMethodID;
  table.NewObjectV=&JvmNewObjectV;
  table.Throw=&JvmThrow;
  table.ThrowNew=&JvmThrowNew;
  const auto call=C9Find_libnativehelper("jniThrowExceptionFmt");
  ASSERT_NE(call, nullptr);
  for(int v=0;v<2;++v) {
    Reset(v);
    Words e, a;
    // The second text does not fit into the 512 bytes that the library gives it.
    const std::string name=v ? std::string(600, 'n') : "resource";
    CheckThrow(call, Jvm::kWorks, e, a, "%s %d %u %x %c %ld|%lu %lx %lld %zu %p %05d %%", name.c_str(),
               v ? INT32_MIN : 42, 0xfedcba98u, 0x81u, static_cast<int>('q'), -0x123456789abcL,
               0xfedcba9876543210UL, 0x8000000000000001UL, -9LL, size_t{0x123456789a}, Argument<void*>(3), 77);
    // The library formats with vsnprintf, so these work too, and so does the text after them.
    CheckThrow(call, Jvm::kWorks, e, a, "[%i] end", v ? INT32_MIN : 42);
    CheckThrow(call, Jvm::kWorks, e, a, "[%X] end", 0xfedcba98u);
    CheckThrow(call, Jvm::kWorks, e, a, "[%.3s] end", "abcdef");
    CheckThrow(call, Jvm::kWorks, e, a, "[%-5s] end", "ab");
    CheckThrow(call, Jvm::kWorks, e, a, "[%f] end", v ? -2.25 : 1.5);
    CheckThrow(call, Jvm::kWorks, e, a, "%d [%f] %s [%f] end", 7, 0.5, "between", -1024.125);
    // More of both kinds than there are registers: the rest shares the stack, in order.
    CheckThrow(call, Jvm::kWorks, e, a, "%d%d%d%d%d %d [%.1f%.1f%.1f%.1f%.1f%.1f%.1f%.1f %.1f] %d %s", 1, 2, 3, 4,
               5, 6, 0.5, 1.5, 2.5, 3.5, 4.5, 5.5, 6.5, 7.5, 8.5, 7, "end");
    // A function with one or no named argument leaves more registers than x86-64 has.
    CheckThrow<1>(call, Jvm::kWorks, e, a, "%d%d%d%d%d%d%d %d %s [%.1f] %ld", 1, 2, 3, 4, 5, 6, 7, 8, "text",
                  2.5, -9L);
    CheckThrow<0>(call, Jvm::kWorks, e, a, "%d%d%d%d%d%d%d%d %d %s [%.1f] %ld", 1, 2, 3, 4, 5, 6, 7, 8, 9,
                  "text", 2.5, -10L);
    // Without the class, or when the throw fails, the exception of that failure stays pending.
    CheckThrow(call, Jvm::kNoClass, e, a, "text %d", 1);
    CheckThrow(call, Jvm::kNoMemory, e, a, "text %d", 1);
    Receipt("forward:libnativehelper:jniThrowExceptionFmt", v, e, a);
  }
}

// The on-load hook takes the mapped VM itself, not a thread's JNIEnv.
jint ExtraOnLoad(JavaVM* vm, void* reserved) {
  ++calls;
  observed={Bits(vm), Bits(reserved)};
  return vector_id ? JNI_EVERSION : JNI_VERSION_1_6;
}
static_assert(std::is_same_v<decltype(&ExtraOnLoad), decltype(&JNI_OnLoad)>);
TEST(DISABLED_DigitalisC9Jni, extra_JNI_OnLoad) {
  const auto call=C9Find_libwebviewchromium_plat_support("JNI_OnLoad");
  ASSERT_NE(call, nullptr);
  auto reject=[&](JavaVM* vm, HostCode callee) {
    Reset(0);
    Frame frame;
    frame.Put(vm);
    frame.Put(Argument<void*>(2));
    call(callee, &frame.state);
    EXPECT_EQ(frame.Result<jint>(), Bits(JNI_ERR));
    EXPECT_EQ(calls, 0u);
  };
  // C9 starts each case in its own process. Also allow running the suite together.
  if (GetHostJavaVM() == nullptr) {
    reject(&host_vm, AsHostCode(&ExtraOnLoad));
    ASSERT_EQ(GetHostJavaVM(), nullptr);
  }
  Init();
  for(int v=0;v<2;++v) {
    Reset(v);
    void* reserved=v ? Argument<void*>(1) : nullptr;
    Frame frame;
    frame.Put(guest_vm);
    frame.Put(reserved);
    call(AsHostCode(&ExtraOnLoad), &frame.state);
    Words e{Bits(&host_vm), Bits(reserved), 1, Bits(v ? JNI_EVERSION : JNI_VERSION_1_6)};
    Words a=observed;
    Append(a, {calls, frame.Result<jint>()});
    Receipt("forward:libwebviewchromium_plat_support:JNI_OnLoad", v, e, a);
  }
  JavaVM other=host_vm;
  reject(nullptr, AsHostCode(&ExtraOnLoad));
  reject(&other, AsHostCode(&ExtraOnLoad));
  reject(&host_vm, AsHostCode(&ExtraOnLoad));
  reject(guest_vm, nullptr);
  reject(guest_vm, AsHostCode(DoBadThunk));
}

// The three functions register native methods with the host VM. They get the host's
// environment of the calling thread, whatever the guest passes. A thread that the VM
// does not know is attached for the call and detached after it.
constexpr uint64_t kGetEnv=0x2101, kAttach=0x2102, kRegister=0x2103, kDetach=0x2104;
jint ExtraGetEnv(JavaVM* vm, void** env, jint version) {
  ++calls;
  Append(observed, {kGetEnv, Bits(vm), Semantic(version)});
  if(vector_id) { *env=nullptr; return JNI_EDETACHED; }
  *env=&host_env[0];
  return JNI_OK;
}
jint ExtraAttach(JavaVM* vm, JNIEnv** env, void* args) {
  ++calls;
  Append(observed, {kAttach, Bits(vm), Bits(args)});
  *env=&host_env[1];
  return JNI_OK;
}
jint ExtraDetach(JavaVM* vm) {
  ++calls;
  Append(observed, {kDetach, Bits(vm)});
  return JNI_OK;
}
jint ExtraNoAttach(JavaVM*, JNIEnv** env, void*) { *env=nullptr; return JNI_ERR; }
void ExtraRegister(JNIEnv* env) {
  ++calls;
  Append(observed, {kRegister, Bits(env)});
}
void CheckRegister(const char* key, const char* symbol) {
  Init();
  vm_table.GetEnv=&ExtraGetEnv;
  vm_table.AttachCurrentThread=&ExtraAttach;
  vm_table.DetachCurrentThread=&ExtraDetach;
  const auto call=C9Find_libwebviewchromium_plat_support(symbol);
  ASSERT_NE(call, nullptr);
  ASSERT_EQ(GetHostJavaVM(), &host_vm);
  const auto vm=Bits(&host_vm);
  for(int v=0;v<2;++v) {
    Reset(v);
    Frame frame;
    frame.Put(guest_env[1-v]);
    call(AsHostCode(&ExtraRegister), &frame.state);
    Words e{kGetEnv, vm, Semantic(JNI_VERSION_1_6)};
    if(v) Append(e, {kAttach, vm, 0});
    Append(e, {kRegister, Bits(&host_env[v])});
    if(v) Append(e, {kDetach, vm});
    e.push_back(v ? 4 : 2);
    Words a=observed;
    a.push_back(calls);
    Receipt(key, v, e, a);
  }
  // No environment at all: the host function must not run.
  Reset(1);
  vm_table.AttachCurrentThread=&ExtraNoAttach;
  Frame frame;
  frame.Put(guest_env[0]);
  call(AsHostCode(&ExtraRegister), &frame.state);
  EXPECT_EQ(observed, (Words{kGetEnv, vm, Semantic(JNI_VERSION_1_6)}));
}
TEST(DISABLED_DigitalisC9Jni, extra_ZN7android19RegisterDrawFunctorEP7_JNIEnv) {
  CheckRegister("forward:libwebviewchromium_plat_support:_ZN7android19RegisterDrawFunctorEP7_JNIEnv",
                "_ZN7android19RegisterDrawFunctorEP7_JNIEnv");
}
TEST(DISABLED_DigitalisC9Jni, extra_ZN7android21RegisterDrawGLFunctorEP7_JNIEnv) {
  CheckRegister("forward:libwebviewchromium_plat_support:_ZN7android21RegisterDrawGLFunctorEP7_JNIEnv",
                "_ZN7android21RegisterDrawGLFunctorEP7_JNIEnv");
}
TEST(DISABLED_DigitalisC9Jni, extra_ZN7android21RegisterGraphicsUtilsEP7_JNIEnv) {
  CheckRegister("forward:libwebviewchromium_plat_support:_ZN7android21RegisterGraphicsUtilsEP7_JNIEnv",
                "_ZN7android21RegisterGraphicsUtilsEP7_JNIEnv");
}

// The host calls the guest's callback with a name and a binder that the guest only
// hands back. The guest function stores its three arguments and counts the call.
constexpr uint64_t kNotify=0x2201;
using OnRegister=void(*)(const char*, void*, void*);
void* ExtraNotify(const char* instance, OnRegister callback, void* cookie) {
  ++calls;
  observed={kNotify, Bits(instance), callback!=nullptr, Bits(cookie)};
  if(callback) callback(Argument<const char*>(5), Argument<void*>(6), cookie);
  return Result<void*>();
}
TEST(DISABLED_DigitalisC9Jni, extra_AServiceManager_registerForServiceNotifications) {
  Init();
  const auto call=C9Find_libbinder_ndk("AServiceManager_registerForServiceNotifications");
  ASSERT_NE(call, nullptr);
  const uint32_t code[]={
      0xf9000040u,   // str x0,[x2]
      0xf9000441u,   // str x1,[x2,#8]
      0xf9000842u,   // str x2,[x2,#16]
      0xf9400c49u,   // ldr x9,[x2,#24]
      0x91000529u,   // add x9,x9,#1
      0xf9000c49u,   // str x9,[x2,#24]
      0xd65f03c0u};  // ret
  const GuestAddr recorder=MakeGuestExecRegion(code);
  alignas(16) static std::array<uint64_t, 4> cookie;
  for(int v=0;v<2;++v) {
    Reset(v);
    cookie.fill(0);
    const auto instance=Argument<const char*>(1);
    Frame frame;
    frame.Put(instance); frame.Put(reinterpret_cast<void*>(recorder)); frame.Put(cookie.data());
    call(AsHostCode(&ExtraNotify), &frame.state);
    const Words e{kNotify, Bits(instance), 1, Bits(cookie.data()), 1, Bits(Result<void*>()),
                  Bits(Argument<const char*>(5)), Bits(Argument<void*>(6)), Bits(cookie.data()), 1};
    Words a=observed;
    Append(a, {calls, frame.Result<void*>(), cookie[0], cookie[1], cookie[2], cookie[3]});
    Receipt("forward:libbinder_ndk:AServiceManager_registerForServiceNotifications", v, e, a);
  }
  // A guest without a callback must not look like one that has it.
  Reset(0);
  Frame frame;
  frame.Put(Argument<const char*>(1)); frame.Put(static_cast<void*>(nullptr)); frame.Put(cookie.data());
  call(AsHostCode(&ExtraNotify), &frame.state);
  EXPECT_EQ(observed[2], 0u);
}
