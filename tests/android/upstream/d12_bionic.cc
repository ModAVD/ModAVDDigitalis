// SPDX-License-Identifier: Apache-2.0
#include <gtest/gtest.h>
#include <android/fdsan.h>
#include <sys/system_properties.h>
#include <dlfcn.h>
#include <malloc.h>
#include <pthread.h>
#include <semaphore.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
template<typename F> F Sym(const char* name) { return reinterpret_cast<F>(dlsym(RTLD_DEFAULT,name)); }
bool Wait(sem_t* sem) {
  int rc;
  do { rc=sem_wait(sem); } while(rc<0 && errno==EINTR);
  return rc==0;
}
TEST(D12, Stack) {
  pthread_attr_t a;
  ASSERT_EQ(pthread_getattr_np(pthread_self(),&a),0);
  void* bottom=nullptr; size_t size=0;
  ASSERT_EQ(pthread_attr_getstack(&a,&bottom,&size),0); pthread_attr_destroy(&a);
  const uintptr_t lo=reinterpret_cast<uintptr_t>(bottom), here=reinterpret_cast<uintptr_t>(&a);
  EXPECT_GE(here,lo); EXPECT_LT(here-lo,size);
}
// The ARM64 libc.so keeps __get_thread_stack_top for itself. Its one caller there,
// android_unsafe_frame_pointer_chase, is exported and follows the frame pointers up to that
// address. With a top below the caller's frame the walk ends after one return address.
using Chase=size_t(*)(uintptr_t*,size_t);
struct Walk {
  static constexpr size_t kRoom=64;
  uintptr_t found[kRoom]{};
  uintptr_t own[3]{};  // the return addresses as the functions themselves see them
  void* frames[3]{};
  size_t count=0;
};
#define WALK_NOTE(w,i) (w)->own[i]=reinterpret_cast<uintptr_t>(__builtin_return_address(0)); (w)->frames[i]=__builtin_frame_address(0)
__attribute__((noinline)) void WalkInner(Walk* w,Chase chase) {
  WALK_NOTE(w,0); w->count=chase(w->found,Walk::kRoom); __asm__ volatile("":::"memory");
}
__attribute__((noinline)) void WalkMiddle(Walk* w,Chase chase) {
  WALK_NOTE(w,1); WalkInner(w,chase); __asm__ volatile("":::"memory");
}
__attribute__((noinline)) void WalkOuter(Walk* w,Chase chase) {
  WALK_NOTE(w,2); WalkMiddle(w,chase); __asm__ volatile("":::"memory");
}
#undef WALK_NOTE
void CheckWalk(const Walk& w) {
  // The first address is in WalkInner, then come those of the three functions.
  ASSERT_GE(w.count,4u);
  EXPECT_NE(w.found[0],0u);
  for(size_t i=0;i<3;++i) EXPECT_EQ(w.found[i+1],w.own[i])<<i;
}
TEST(D12, FrameWalk) {
  static Chase chase;
  chase=Sym<Chase>("android_unsafe_frame_pointer_chase"); ASSERT_NE(chase,nullptr);
  Walk main_walk; WalkOuter(&main_walk,chase); CheckWalk(main_walk);
  // Another thread has another stack, and so another top.
  Walk thread_walk; pthread_t t;
  ASSERT_EQ(pthread_create(&t,nullptr,[](void* w)->void* { WalkOuter(static_cast<Walk*>(w),chase); return nullptr; },&thread_walk),0);
  ASSERT_EQ(pthread_join(t,nullptr),0); CheckWalk(thread_walk);
}
TEST(D12, DetachedHandshake) {
  struct Context { sem_t start,done; int value=0; };
  static Context c;
  ASSERT_EQ(sem_init(&c.start,0,0),0); ASSERT_EQ(sem_init(&c.done,0,0),0);
  pthread_t t;
  ASSERT_EQ(pthread_create(&t,nullptr,[](void* arg)->void* {
    auto* c=static_cast<Context*>(arg);
    if(Wait(&c->start)) c->value=739;
    sem_post(&c->done); return nullptr;
  },&c),0);
  int detached=pthread_detach(t); sem_post(&c.start);
  ASSERT_TRUE(Wait(&c.done)); EXPECT_EQ(c.value,739); EXPECT_EQ(detached,0);
  // Static lifetime; process exit also retires the detached thread.
}
TEST(D12, ThreadIdentity) {
  const auto self=pthread_self(); char original[16]{}, actual[16]{};
  ASSERT_EQ(pthread_getname_np(self,original,sizeof(original)),0);
  ASSERT_EQ(pthread_setname_np(self,"d12-worker"),0);
  ASSERT_EQ(pthread_getname_np(self,actual,sizeof(actual)),0);
  EXPECT_STREQ(actual,"d12-worker"); EXPECT_EQ(pthread_setname_np(self,original),0);
  EXPECT_EQ(pthread_gettid_np(self),syscall(SYS_gettid));
  clockid_t clock; ASSERT_EQ(pthread_getcpuclockid(self,&clock),0);
  timespec before{},after{}; ASSERT_EQ(clock_gettime(clock,&before),0);
  ASSERT_EQ(clock_gettime(clock,&after),0);
  EXPECT_TRUE(after.tv_sec>before.tv_sec || (after.tv_sec==before.tv_sec && after.tv_nsec>=before.tv_nsec));
}
TEST(D12, Scheduling) {
  auto self=pthread_self(); int pol=-1; sched_param p{};
  ASSERT_EQ(pthread_getschedparam(self,&pol,&p),0);
  ASSERT_EQ(pthread_setschedparam(self,pol,&p),0);
  auto setprio=Sym<int(*)(pthread_t,int)>("pthread_setschedprio"); ASSERT_NE(setprio,nullptr);
  ASSERT_EQ(setprio(self,p.sched_priority),0);
  int again=-1; sched_param q{}; ASSERT_EQ(pthread_getschedparam(self,&again,&q),0);
  EXPECT_EQ(again,pol); EXPECT_EQ(p.sched_priority,q.sched_priority);
}
TEST(D12, SignalPayload) {
  sigset_t mask,old; sigemptyset(&mask); sigaddset(&mask,SIGUSR1);
  ASSERT_EQ(pthread_sigmask(SIG_BLOCK,&mask,&old),0);
  sigval v{}; v.sival_int=773;
  auto sendq=Sym<int(*)(pthread_t,int,sigval)>("pthread_sigqueue"); ASSERT_NE(sendq,nullptr);
  ASSERT_EQ(sendq(pthread_self(),SIGUSR1,v),0);
  timespec limit{30,0}; siginfo_t info{};
  ASSERT_EQ(sigtimedwait(&mask,&info,&limit),SIGUSR1); EXPECT_EQ(info.si_value.sival_int,773);
  EXPECT_EQ(pthread_sigmask(SIG_SETMASK,&old,nullptr),0);
}
TEST(D12, Jumps) {
  sigjmp_buf s; int n=sigsetjmp(s,1); if(!n) siglongjmp(s,37); EXPECT_EQ(n,37);
  jmp_buf j; int k=_setjmp(j); if(!k) _longjmp(j,53); EXPECT_EQ(k,53);
}
TEST(D12, Aligned) {
  void* p=nullptr; ASSERT_EQ(posix_memalign(&p,128,896),0); ASSERT_NE(p,nullptr);
  EXPECT_EQ(reinterpret_cast<uintptr_t>(p)%128,0u); memset(p,0x33,896);
  EXPECT_GE(malloc_usable_size(p),896u); free(p);
  void* a=aligned_alloc(64,512); ASSERT_NE(a,nullptr); EXPECT_EQ(reinterpret_cast<uintptr_t>(a)%64,0u); free(a);
  void* b=memalign(256,351); ASSERT_NE(b,nullptr); EXPECT_EQ(reinterpret_cast<uintptr_t>(b)%256,0u); free(b);
}
TEST(D12, Resize) {
  void* p=malloc(64); ASSERT_NE(p,nullptr); memset(p,0xac,64);
  p=realloc(p,177); ASSERT_NE(p,nullptr);
  auto* bytes=static_cast<unsigned char*>(p); EXPECT_EQ(bytes[0],0xac); EXPECT_EQ(bytes[63],0xac);
  void* q=reallocarray(p,23,17); ASSERT_NE(q,nullptr);
  bytes=static_cast<unsigned char*>(q); EXPECT_EQ(bytes[0],0xac); EXPECT_EQ(bytes[63],0xac); free(q);
}
TEST(D12, AllocatorXml) {
  FILE* f=tmpfile(); ASSERT_NE(f,nullptr); ASSERT_EQ(malloc_info(0,f),0);
  ASSERT_EQ(fseek(f,0,SEEK_SET),0); char prefix[65]{}; ASSERT_GT(fread(prefix,1,64,f),0U);
  EXPECT_NE(strstr(prefix,"<malloc"),nullptr); fclose(f);
}
TEST(D12, Property) {
  const char* key="ro.build.version.sdk"; const prop_info* p=__system_property_find(key);
  ASSERT_NE(p,nullptr);
  struct Row{char name[PROP_NAME_MAX]{};char value[PROP_VALUE_MAX]{};int calls=0;} r;
  __system_property_read_callback(p,[](void* cookie,const char* name,const char* val,uint32_t){
    auto& r=*static_cast<Row*>(cookie); ++r.calls;
    snprintf(r.name,sizeof(r.name),"%s",name); snprintf(r.value,sizeof(r.value),"%s",val);
  },&r);
  EXPECT_EQ(r.calls,1); EXPECT_STREQ(r.name,key); EXPECT_STREQ(r.value,"37");
}
std::atomic<int> destroyed{0};
struct Destructor {int n=0; ~Destructor(){destroyed.store(n);} };
TEST(D12, TlsDtor) {
  pthread_t t;
  ASSERT_EQ(pthread_create(&t,nullptr,[](void*)->void* {
    thread_local Destructor d; d.n=43; return nullptr;
  },nullptr),0);
  ASSERT_EQ(pthread_join(t,nullptr),0); EXPECT_EQ(destroyed.load(),43);
}
TEST(D12, HeapControlQuery) {
  // Documented positive operation, not a deliberately corrupt allocation.
  EXPECT_EQ(mallopt(M_PURGE,0),1);
}
TEST(D12, Mutant) {
  // Deliberate producer corruption in a valid private allocation. The driver
  // requires this exact 64-bit-independent wrong value, not just a red exit.
  unsigned char* p=static_cast<unsigned char*>(malloc(4)); ASSERT_NE(p,nullptr);
  p[1]=0x57; p=static_cast<unsigned char*>(realloc(p,16)); ASSERT_NE(p,nullptr);
  p[1]^=1; int got=p[1]; free(p); EXPECT_EQ(got,0x57)<<"d12-owned-byte="<<got;
}
}  // namespace
