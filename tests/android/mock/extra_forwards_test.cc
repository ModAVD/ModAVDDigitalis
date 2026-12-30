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
// address. The wrapper formats the text and throws it itself. ThrowNew gets a buffer of
// the wrapper, so the text is compared here. The other JNI functions record themselves.
constexpr uint64_t kThrowNew=0x2001;
std::string wanted_text;
jint ExtraThrowNew(JNIEnv* env, jclass type, const char* text) {
  Begin(kThrowNew, env, type);
  observed.push_back(text && wanted_text==text);
  return vector_id ? JNI_ERR : JNI_OK;
}
jclass NoClass(JNIEnv*, const char*) { return nullptr; }
#define EXTRA_FORMAT "%s %d %u %x %c %ld|%lu %lx %lld %zu %p %05d %%"
TEST(DISABLED_DigitalisC9Jni, extra_jniThrowExceptionFmt) {
  Init();
  table.ThrowNew=&ExtraThrowNew;
  const auto call=C9Find_libnativehelper("jniThrowExceptionFmt");
  ASSERT_NE(call, nullptr);
  for(int v=0;v<2;++v) {
    Reset(v);
    // The second text does not fit into the 512 bytes that the library gives it.
    const std::string name=v ? std::string(600, 'n') : "resource";
    const auto type=Argument<const char*>(1);
    const int a=v ? INT32_MIN : 42;
    const unsigned b=0xfedcba98u, c=0x81u;
    const long d=-0x123456789abcL;
    const unsigned long e1=0xfedcba9876543210UL, f=0x8000000000000001UL;
    const long long g=-9;
    const size_t h=0x123456789aUL;
    const auto p=Argument<void*>(3);
    char text[512];
    std::snprintf(text, sizeof(text), EXTRA_FORMAT, name.c_str(), a, b, c, 'q', d, e1, f, g, h, p, 77);
    wanted_text=text;
    // The list of a variadic function with three named arguments: the next five are in
    // the saved registers, the others on the stack.
    alignas(16) std::array<uint64_t, 8> saved{0, 0, 0, Bits(name.c_str()), Bits(a), Bits(b), Bits(c),
                                              Bits(static_cast<int>('q'))};
    alignas(16) std::array<uint64_t, 16> vectors{};
    alignas(16) std::array<uint64_t, 8> stack{Bits(d), Bits(e1), Bits(f), Bits(g), Bits(h), Bits(p), Bits(77)};
    VaList list{stack.data(), saved.data()+saved.size(), vectors.data()+vectors.size(), -5*8, -8*16};
    Frame frame;
    frame.Put(guest_env[v]); frame.Put(type); frame.Put(static_cast<const char*>(EXTRA_FORMAT));
    frame.Put(&list);
    call(nullptr, &frame.state);
    const auto env=Bits(&host_env[v]), found=Bits(Result<jclass>());
    Words e{@ExceptionCheck@, env};
    if(v) Append(e, {@ExceptionClear@, env});
    Append(e, {@FindClass@, env, Bits(type), kThrowNew, env, found, 1, @DeleteLocalRef@, env, found});
    e.push_back(v ? 5 : 4);
    e.push_back(Bits(v ? -1 : 0));
    Words actual=observed;
    actual.push_back(calls);
    actual.push_back(frame.Result<int>());
    Receipt("forward:libnativehelper:jniThrowExceptionFmt", v, e, actual);
  }
  // Without the class nothing is thrown, and the caller learns it.
  Reset(0);
  table.FindClass=&NoClass;
  Frame frame;
  VaList none{};
  frame.Put(guest_env[0]); frame.Put("missing/Type"); frame.Put("text"); frame.Put(&none);
  call(nullptr, &frame.state);
  EXPECT_EQ(frame.Result<int>(), Bits(-1));
  EXPECT_EQ(calls, 2u);  // ExceptionCheck before and after the lookup
}
#undef EXTRA_FORMAT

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
