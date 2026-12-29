// SPDX-License-Identifier: Apache-2.0
// Included inside berberis::c9::jni::d12, alongside original product wrapper bodies.
struct AImageDecoder {};
struct AImageDecoderFrameInfo {};
struct ARect { int32_t left,top,right,bottom; };
static_assert(sizeof(ARect)==16);
ARect Rect(int v) { return v ? ARect{1,7,37,43} : ARect{4,9,59,71}; }
uint64_t Pair(int32_t a,int32_t b) {
  return uint32_t(a) | (static_cast<uint64_t>(static_cast<uint32_t>(b))<<32);
}
int AImageDecoder_setCrop(AImageDecoder* d,ARect r) {
  ++calls; observed={Bits(d),Bits(r.left),Bits(r.top),Bits(r.right),Bits(r.bottom)};
  return 3+vector_id;
}
ARect AImageDecoderFrameInfo_getFrameRect(const AImageDecoderFrameInfo* i) {
  ++calls; observed={Bits(i)}; return Rect(vector_id);
}
template <typename F> void Check_AImageDecoder_setCrop(const char* key,int v,F wrapper) {
  Frame f; auto* d=Argument<AImageDecoder*>(2); auto r=Rect(v);
  f.Put(d); f.Put(Pair(r.left,r.top)); f.Put(Pair(r.right,r.bottom)); wrapper(nullptr,&f.state);
  auto a=observed; Append(a,{calls,f.Result<int>()});
  Receipt(key,v,{Bits(d),Bits(r.left),Bits(r.top),Bits(r.right),Bits(r.bottom),1,Bits(3+v)},a);
}
template <typename F> void Check_AImageDecoderFrameInfo_getFrameRect(const char* key,int v,F wrapper) {
  Frame f; auto* i=Argument<AImageDecoderFrameInfo*>(3); auto r=Rect(v); f.Put(i); wrapper(nullptr,&f.state);
  auto a=observed; Append(a,{calls,f.state.cpu.x[0],f.state.cpu.x[1]});
  Receipt(key,v,{Bits(i),1,Pair(r.left,r.top),Pair(r.right,r.bottom)},a);
}
jobject AFileDescriptor_create(JNIEnv* env) { return Ordinary<jobject>(910,env); }
int AFileDescriptor_getFd(JNIEnv* env,jobject fd) { return Ordinary<int>(911,env,fd); }
void AFileDescriptor_setFd(JNIEnv* env,jobject fd,int n) { Begin(912,env,fd,n); }
template <typename F> void Check_AFileDescriptor_create(const char* key,int v,F wrapper) {
  Frame f; f.Put(guest_env[v]); wrapper(nullptr,&f.state); auto e=Expect(910),a=observed;
  Append(e,{1,Bits(Result<jobject>())}); Append(a,{calls,f.Result<jobject>()}); Receipt(key,v,e,a);
}
template <typename F> void Check_AFileDescriptor_getFd(const char* key,int v,F wrapper) {
  Frame f; auto fd=Argument<jobject>(1); f.Put(guest_env[v]); f.Put(fd); wrapper(nullptr,&f.state);
  auto e=Expect(911,fd),a=observed;
  Append(e,{1,Bits(Result<int>())}); Append(a,{calls,f.Result<int>()}); Receipt(key,v,e,a);
}
template <typename F> void Check_AFileDescriptor_setFd(const char* key,int v,F wrapper) {
  Frame f; auto fd=Argument<jobject>(1); int n=39+v; f.Put(guest_env[v]); f.Put(fd); f.Put(n);
  wrapper(nullptr,&f.state); auto e=Expect(912,fd,n),a=observed;
  Append(e,{1}); Append(a,{calls}); Receipt(key,v,e,a);
}
// These final two accept VM OUT parameters, not input JNIEnv pointers.
jint D12_JNI_CreateJavaVM(JavaVM** vm,JNIEnv** env,void* arg) {
  ++calls; observed={vm!=nullptr,env!=nullptr,Bits(arg)}; return JNI_ERR;
}
jint D12_JNI_GetCreatedJavaVMs(JavaVM** vm,jsize n,jsize* size) {
  ++calls; observed={vm!=nullptr,Bits(n),size!=nullptr};
  if(n==0 && size){ *size=0; return JNI_OK; }
  if(vm && n==1 && size){ *vm=&host_vm; *size=1; return JNI_OK; } return JNI_ERR;
}
template <typename F> void Check_JNI_CreateJavaVM(const char* key,int v,F wrapper) {
  Frame f; JavaVM* vm=nullptr; JNIEnv* env=nullptr; auto arg=Argument<void*>(1);
  f.Put(&vm); f.Put(&env); f.Put(arg); wrapper(nullptr,&f.state);
  auto a=observed; Append(a,{calls,vm==nullptr,env==nullptr,f.Result<jint>()});
  Receipt(key,v,{1,1,Bits(arg),1,1,1,Bits(JNI_ERR)},a);
}
template <typename F> void Check_JNI_GetCreatedJavaVMs(const char* key,int v,F wrapper) {
  Frame f; JavaVM* vm=nullptr; jsize n=-1; f.Put(&vm); f.Put(static_cast<jsize>(1)); f.Put(&n);
  wrapper(nullptr,&f.state); auto a=observed;
  Append(a,{calls,Bits(vm),Bits(n),f.Result<jint>()});
  Receipt(key,v,{1,1,1,1,Bits(guest_vm),1,Bits(JNI_OK)},a);
  // No room for a VM: the count is zero and the buffer stays as it is.
  Frame none; vm=nullptr; n=-1; none.Put(&vm); none.Put(static_cast<jsize>(0)); none.Put(&n);
  wrapper(nullptr,&none.state);
  EXPECT_EQ(vm,nullptr); EXPECT_EQ(n,0); EXPECT_EQ(none.Result<jint>(),Bits(JNI_OK));
}
