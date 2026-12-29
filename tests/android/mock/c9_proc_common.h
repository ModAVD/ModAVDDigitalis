// SPDX-License-Identifier: Apache-2.0
// Ordinary public proc-address call fixtures. No graphics service or driver.
#pragma once
#include "digitalis_ci_c9_common.h"
#include <set>
#include <initializer_list>
#include <utility>
namespace berberis::c9::proc {
enum class Route { EglCore, EglAngle, Instance, Device, Global };
enum class Fault { None, Identity, DropArg, ExtraArg, Width, SwapIntegers };
// Only the explicitly named public array/byte length relationships, and the
// three ordinary GL pointer queries, use constrained values. All other
// scalar slots get independent full-width values from the ordinary oracle.
enum class ArgumentRule : uint8_t {
  Full, Count, Bytes, PointerCount, PointerBytes, SampleCount,
  SmallCount, Stride, PointerQuery
};
using ArgumentRules = std::array<ArgumentRule,32>;
inline ArgumentRules Rules(std::initializer_list<std::pair<size_t,ArgumentRule>> list) {
  ArgumentRules result{};
  for(auto [slot,rule]:list) result.at(slot)=rule;
  return result;
}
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
  ArgumentRules rules;
  bool boolean_result;
  Fault fault;
  int swap_left=-1;
  int swap_right=-1;
};
inline thread_local Values local;
inline thread_local Words target_values;
inline thread_local uint64_t target_calls=0;

inline thread_local bool boolean_result=false;
// Sizes are kept inside one owned 256-byte cell and counts inside the
// 32 initialized elements below; slot-specific counts stay distinct.
// Sample count and GL ordinary pointer-query values are public constants.
inline uint64_t Bound(unsigned slot,ArgumentRule rule) {
  switch(rule) {
    case ArgumentRule::Count:
    case ArgumentRule::PointerCount: return 2+slot+8*local.vector;
    case ArgumentRule::Bytes:
    case ArgumentRule::PointerBytes: return 64+4*slot+64*local.vector;
    case ArgumentRule::SampleCount: return local.vector?64:1;
    case ArgumentRule::SmallCount: return 2+local.vector;
    case ArgumentRule::Stride: return 8+8*local.vector;
    case ArgumentRule::PointerQuery: return 0x808e+local.vector;
    case ArgumentRule::Full: break;
  }
  ADD_FAILURE() << "Unexpected bounded ordinary argument rule";
  return 0;
}
template<typename T> T Argument(unsigned slot,ArgumentRule rule) {
  if constexpr(std::is_pointer_v<T>) {
    T p=local.Get<T>(slot);
    using P=std::remove_cv_t<std::remove_pointer_t<T>>;
    if constexpr(std::is_arithmetic_v<P> || std::is_enum_v<P> || std::is_pointer_v<P>) {
      static_assert(sizeof(P)<=8);
      auto* writable=const_cast<P*>(p);
      for(unsigned j=0;j<32;++j) {
        // Every pointed-to element is owned and in range. The address, not
        // the external GPU meaning of the elements, is the ABI observation.
        if constexpr(std::is_pointer_v<P>) writable[j]=local.Get<P>(32+j%8);
        else writable[j]=static_cast<P>(1+j+local.vector);
      }
      if(rule==ArgumentRule::PointerCount || rule==ArgumentRule::PointerBytes) {
        if constexpr(std::is_integral_v<P> && !std::is_same_v<P,bool>)
          writable[0]=static_cast<P>(Bound(slot,rule));
        else ADD_FAILURE() << "Public scalar count pointer has wrong type";
      } else EXPECT_EQ(rule,ArgumentRule::Full);
    } else EXPECT_EQ(rule,ArgumentRule::Full);
    return p;
  } else if constexpr(std::is_enum_v<T>) {
    static_assert(sizeof(T)>=4, "ordinary Vulkan enum has 32-bit representation");
    if(rule!=ArgumentRule::Full) return static_cast<T>(Bound(slot,rule));
    // Public Vulkan enum representations have the ordinary integer ABI.
    // Use a separate slot-specific representable range, without calling a
    // real GPU operation or claiming these are valid driver command enums.
    return static_cast<T>(0x100+slot+0x100*local.vector);
  } else if constexpr(std::is_integral_v<T> && !std::is_same_v<T,bool>) {
    if(rule!=ArgumentRule::Full) return static_cast<T>(Bound(slot,rule));
    return local.Get<T>(slot);
  } else {
    EXPECT_EQ(rule,ArgumentRule::Full);
    return local.Get<T>(slot);
  }
}
template<typename R> R Result() {
  if constexpr(std::is_void_v<R>) return;
  else if constexpr(std::is_enum_v<R>) return static_cast<R>(local.vector?1:0);
  else if constexpr(std::is_integral_v<R>) {
    if(boolean_result) return static_cast<R>(local.vector?1:0);
    return local.Get<R>(20);
  } else return local.Get<R>(20);
}
// For the actual wrong-slot control, change two same-type integer guest
// inputs in the ABI frame before the real wrapper runs. Keep the independent
// expected words unchanged. The fake target records the received values;
// unlike a fabricated receipt, the mismatch must occur in the real call.
template<typename T>
void PutInput(Frame& frame,T arg,size_t slot,const Row& row,const Words& expected) {
  if(row.fault==Fault::SwapIntegers &&
      (static_cast<int>(slot)==row.swap_left || static_cast<int>(slot)==row.swap_right)) {
    if constexpr(std::is_integral_v<T> && !std::is_same_v<T,bool>) {
      const auto peer=static_cast<int>(slot)==row.swap_left?row.swap_right:row.swap_left;
      using U=std::make_unsigned_t<T>;
      frame.Put(std::bit_cast<T>(static_cast<U>(expected.at(1+peer))));
    } else {
      ADD_FAILURE() << "Wrong type in ordinary integer swap control";
      frame.Put(arg);
    }
  } else frame.Put(arg);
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
  template<size_t... I> static auto Arguments(const ArgumentRules& rules,std::index_sequence<I...>) {
    (void)rules;
    return std::tuple<A...>{Argument<A>(I,rules[I])...};
  }
  __attribute__((noinline)) static void Run(const Row& row) {
    InitBerberis();
    for(int v=0;v<2;++v) {
      local.Reset(v); target_values.clear(); target_calls=0;
      boolean_result=row.boolean_result;
      static_assert(sizeof...(A)<=32);
      auto args=Arguments(row.rules,std::index_sequence_for<A...>{});
      Words expected_values{row.id};
      std::apply([&](auto... a){(expected_values.push_back(Semantic(a)),...);},args);
      // The pinned ordinary catalogue has at most 17 slots and no C++ bool
      // parameter, so even the narrowest 8-bit representation has space.
      // Refuse to run a fixture whose chosen words would hide a slot swap.
      std::set<uint64_t> distinct(expected_values.begin()+1,expected_values.end());
      ASSERT_EQ(distinct.size(),sizeof...(A)) << row.key << " colliding ordinary argument words";
      Frame frame;
      size_t slot=0;
      (void)slot;
      std::apply([&](auto... a){(PutInput(frame,a,slot++,row,expected_values),...);},args);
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
auto Register(const char* suite,const char* test,const char* key,const char* name,Route route,
              ArgumentRules rules,bool boolean_result,int swap_left,int swap_right,
              const char* file,int line) {
  using P=Procedure<Fn>;
  uintptr_t correct=Bits(&P::template Fake<Id>);
  uintptr_t target=correct;
  if constexpr (F==Fault::Identity) target=Bits(&P::template Fake<Id+100000>);
  else if constexpr(F!=Fault::None) target=Bits(&P::template Fake<Id,F>);
  // Identity alone changes the callable address and ID. Drop/extra/width
  // controls alter the local recorder; SwapIntegers changes the actual
  // guest frame before invocation while the recorder itself is unchanged.
  Row row{key,name,route,Id,(F==Fault::Identity?correct:target),target,
          rules,boolean_result,F,swap_left,swap_right};
  return ::testing::RegisterTest(suite,test,nullptr,nullptr,file,line,
                                [row](){return new ProcTest(row,&P::Run);});
}
} // namespace berberis::c9::proc

