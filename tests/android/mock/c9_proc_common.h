// SPDX-License-Identifier: Apache-2.0
// Ordinary public proc-address call fixtures. No graphics service or driver.
#pragma once
#include "digitalis_ci_c9_common.h"
namespace berberis::c9::proc {
enum class Route { EglCore, EglAngle, Instance, Device, Global };
enum class Fault { None, Identity, DropArg, ExtraArg, Width };
struct LookupResult {
  uint64_t count=0;
  bool name_ok=true;
  uint64_t handle=0;
  GuestAddr pc=0;
};
LookupResult LookupProcedure(const char* name,uintptr_t target,Route route,uintptr_t handle);
struct Row {
  const char* key;
  const char* name;
  Route route;
  uint64_t id;
  uintptr_t expected_target;
  uintptr_t actual_target;
  bool wide;
  Fault fault;
};
inline thread_local Values local;
inline thread_local Words target_values;
inline thread_local uint64_t target_calls=0;

template<typename T> T Argument(unsigned slot,bool wide) {
  // Bounded scalar sizes/lengths and initialized local backing storage:
  // no invalid, oversized or service-facing calls. These cases measure the
  // public pointer ABI only, not the meaning of arbitrary GPU payloads.
  if constexpr(std::is_pointer_v<T>) {
    T p=local.Get<T>(slot);
    using P=std::remove_cv_t<std::remove_pointer_t<T>>;
    if constexpr(std::is_arithmetic_v<P> || std::is_enum_v<P> || std::is_pointer_v<P>) {
      auto* writable=const_cast<P*>(p);
      for(unsigned j=0;j<8;++j) {
        if constexpr(std::is_pointer_v<P>) writable[j]=local.Get<P>(32+j);
        else writable[j]=static_cast<P>(1+j+local.vector);
      }
    }
    return p;
  } else if constexpr(std::is_floating_point_v<T>) {
    return local.Get<T>(slot);
  } else if constexpr(std::is_enum_v<T>) {
    return static_cast<T>(local.vector?1:0);
  } else if constexpr(sizeof(T)==8) {
    return wide?local.Get<T>(slot):static_cast<T>(1+slot%3+local.vector);
  } else return static_cast<T>(1+slot%3+local.vector);
}
template<typename R> R Result() {
  if constexpr(std::is_void_v<R>) return;
  else if constexpr(std::is_enum_v<R> || std::is_same_v<R,uint8_t>) return static_cast<R>(local.vector?1:0);
  else return local.Get<R>(20);
}
template<typename Fn> struct Procedure;
template<typename R,typename... A>
struct Procedure<R(*)(A...)> {
  using Fn=R(*)(A...);
  __attribute__((noinline)) static R Record(uint64_t id,Fault fault,A... args) {
    ++target_calls;
    target_values={id,Semantic(args)...};
    if(fault==Fault::DropArg && target_values.size()>1) target_values.pop_back();
    if(fault==Fault::ExtraArg) target_values.push_back(0x9abc);
    if(fault==Fault::Width) {
      size_t i=1;
      bool changed=false;
      [[maybe_unused]] auto narrow=[&](auto arg) {
        using T=decltype(arg);
        if constexpr(std::is_integral_v<T> && sizeof(T)==8) {
          if(!changed) { target_values[i]&=0xffffffffu; changed=true; }
        }
        ++i;
      };
      (narrow(args),...);
      EXPECT_TRUE(changed);
    }
    return Result<R>();
  }
  template<uint64_t Id,Fault F=Fault::None> static R Fake(A...args) {
    return Record(Id,F,args...);
  }
  template<size_t... I> static auto Arguments(bool wide,std::index_sequence<I...>) {
    (void)wide;
    return std::tuple<A...>{Argument<A>(I,wide)...};
  }
  __attribute__((noinline)) static void Run(const Row& row) {
    InitBerberis();
    for(int v=0;v<2;++v) {
      local.Reset(v); target_values.clear(); target_calls=0;
      auto args=Arguments(row.wide,std::index_sequence_for<A...>{});
      Words expected_values{row.id};
      std::apply([&](auto... a){(expected_values.push_back(Semantic(a)),...);},args);
      Frame frame;
      std::apply([&](auto... a){(frame.Put(a),...);},args);
      bool egl=row.route==Route::EglCore || row.route==Route::EglAngle;
      uint64_t handle=(egl || row.route==Route::Global)?0:Bits(local.Get<void*>(19));
      LookupResult lookup=LookupProcedure(row.name,row.actual_target,row.route,handle);
      if(!lookup.pc && lookup.name_ok && (lookup.count==0 || lookup.handle==handle)) {
        // A genuine null from the actual registered lookup path is neither
        // a value pass nor an invented failure. Both vectors must agree.
        std::printf("C9_UNSUPPORTED\t%s\t%d\t%llu\t0\n",row.key,v,
                    static_cast<unsigned long long>(lookup.count));
        std::fflush(stdout);
        EXPECT_LE(lookup.count,2u);
        EXPECT_EQ(target_calls,0u);
        continue;
      }
      // Never enter an unexpected address. The negative identity control
      // supplies a different owned fake target, so it remains callable.
      const bool invoked=lookup.pc==row.actual_target && frame.Invoke(lookup.pc);
      uint64_t result=0;
      if constexpr(!std::is_void_v<R>) result=Bits(Result<R>());
      Words expected{row.route==Route::EglAngle?2ULL:1ULL,1,handle,row.expected_target,1,1,result};
      Append(expected,Frame::ExpectedEntry());
      Append(expected,expected_values);
      Words actual{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,invoked,target_calls,frame.Result<R>()};
      Append(actual,frame.entry);
      Append(actual,target_values);
      Receipt(row.key,v,expected,actual);
    }
  }
};
class ProcTest final:public ::testing::Test {
 public:
  using Runner=void(*)(const Row&);
  ProcTest(Row row,Runner run):row_(row),run_(run){}
  void TestBody() override {run_(row_);}
 private:
  Row row_;
  Runner run_;
};
template<typename Fn,uint64_t Id,Fault F=Fault::None>
auto Register(const char* suite,const char* test,const char* key,const char* name,Route route,bool wide,
              const char* file,int line) {
  using P=Procedure<Fn>;
  uintptr_t correct=Bits(&P::template Fake<Id>);
  uintptr_t target=correct;
  if constexpr (F==Fault::Identity) target=Bits(&P::template Fake<Id+100000>);
  else if constexpr(F!=Fault::None) target=Bits(&P::template Fake<Id,F>);
  // The fake observation faults deliberately affect the target's record only.
  // For those, the actual callable address is also the expected address;
  // identity fault alone must show a different address and ID.
  Row row{key,name,route,Id,(F==Fault::Identity?correct:target),target,wide,F};
  return ::testing::RegisterTest(suite,test,nullptr,nullptr,file,line,
                                [row](){return new ProcTest(row,&P::Run);});
}
} // namespace berberis::c9::proc
