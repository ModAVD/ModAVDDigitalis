// SPDX-License-Identifier: Apache-2.0
// Test-only, owned public Vulkan ABI values. No real GPU or external resource.
#pragma once
#define VK_ENABLE_BETA_EXTENSIONS 1
#include <vulkan/vulkan.h>
#include <hardware/hwvulkan.h>
#include <vulkan/vk_android_native_buffer.h>
#include "digitalis_ci_c9_proc_common.h"
#include <algorithm>
#include <initializer_list>
#include <utility>
namespace berberis::c10 {
using c9::Words;
using c9::Bits;
using c9::Append;
using c9::Frame;
using c9::proc::Route;
struct Pattern { unsigned seed; unsigned output; };
alignas(16) inline std::array<std::array<unsigned char,16>,16384> handles{};
template<class T> void Scalar(T& x, Pattern p, unsigned& slot,
                             std::initializer_list<uint64_t> domain={}, bool small=false) {
  const unsigned i=slot++;
  const uint64_t k=i+1+4096*p.seed+8192*p.output;
  if constexpr(std::is_pointer_v<T>) {
    x=reinterpret_cast<T>(handles.at(k%handles.size()).data());
  } else if constexpr(std::is_enum_v<T>) {
    if(domain.size()==0){ ADD_FAILURE()<<"Missing public enum domain"; return; }
    x=static_cast<T>(*(domain.begin()+((i+p.seed+p.output)%domain.size())));
  } else if constexpr(std::is_same_v<T,char>) {
    x=static_cast<char>('a'+((p.seed?i/26:i%26)+7*p.output)%26);
  } else if constexpr(std::is_floating_point_v<T>) {
    x=static_cast<T>((1+k%8191)/8192.0);
  } else if constexpr(std::is_integral_v<T>) {
    if(domain.size())x=static_cast<T>(*(domain.begin()+((i+p.seed+p.output)%domain.size())));
    else if(small)x=static_cast<T>(1+k%3);
    else if constexpr(sizeof(T)>=8)x=static_cast<T>(0x100000000ULL+k);
    else if constexpr(sizeof(T)<4) { const unsigned limit=std::is_signed_v<T>?(1u<<(8*sizeof(T)-1))-1u:(1u<<(8*sizeof(T)))-1u; x=static_cast<T>(1+((p.seed?i/limit:i%limit)+61*p.output)%limit); }
    else x=static_cast<T>(1+k%0x3fff);
  } else {
    static_assert(std::is_scalar_v<T>,"Unsupported ordinary public member");
  }
}
template<class T,class F> void Each(T& x,F f) {
 if constexpr(std::is_array_v<T>) for(auto& e:x) Each(e,f);
 else f(x);
}
template<class T> struct Fields {
 static void Fill(T& x, Pattern p, unsigned& slot) { Scalar(x,p,slot); }
 static void Read(const T& x,Words& w) { w.push_back(Bits(x)); }
 static void Header(const T&,Words&) {}
};
template<class T> struct Block {
 uint64_t before[2]{0x198b3456789123efULL,0x362a5e67fedc9851ULL};
 std::array<T,3> data{};
 uint64_t after[2]{0x748f129abcd67305ULL,0xa2e90675c41b387fULL};
 void Guard(Words& w) const {
   w.insert(w.end(),{before[0],before[1],after[0],after[1]});
 }
};
inline unsigned Count(unsigned variation,bool zero,unsigned slot) {
 // Public optional count/pointer query supports 0; a required count
 // always stays positive. All array allocations have capacity three.
 const unsigned n=(variation+slot)%3;
 return zero?(n==2?3:n):n+1;
}
// This is an ordinary host mock only. Every non-null pNext constructed by
// this fixture names a registered public structure. Do not follow an
// unexpected node or reinterpret it as a different public structure.
template<class Root> struct Chain {
 static constexpr unsigned nodes=0;
 void Attach(Root&,unsigned,Pattern,unsigned&) {}
 static void Shape(const Root&,Words&,unsigned) {}
 static void Read(const Root&,Words&,unsigned) {}
 static void Output(Root&,Pattern,unsigned&,unsigned) {}
 void Guard(Words&) const {}
};
template<class T> bool ReadNode(const void* ptr, ::VkStructureType stype) {
 return ptr && static_cast<const ::VkBaseInStructure*>(ptr)->sType==stype;
}
inline void Receipt(const char* key,unsigned vector,Words expected,Words actual) {
 expected.insert(expected.begin(),expected.size());
 actual.insert(actual.begin(),actual.size());
 std::printf("C10\t%s\t%u\t%s\t%s\n",key,vector,c9::Hex(expected).c_str(),c9::Hex(actual).c_str());
 std::fflush(stdout);
 EXPECT_EQ(expected,actual);
}
template<class R> R Result(Pattern p) {
 if constexpr(std::is_void_v<R>)return;
 else if constexpr(std::is_same_v<R,::VkResult>)return ::VK_SUCCESS;
 else { R r{}; unsigned slot=160;Scalar(r,p,slot);return r; }
}
template<class R> uint64_t ExpectedResult(Pattern p) {
 if constexpr(std::is_void_v<R>)return 0;
 else return Bits(Result<R>(p));
}
// The direct path uses the exact registry-row trampoline, not a scalar
// substitute. Dynamic callers use the real public procedure lookup.
GuestAddr Direct(const char* name,uintptr_t target);
inline c9::proc::LookupResult Lookup(const char* name,uintptr_t target,Route route,
                                    uintptr_t handle,bool direct) {
 if(direct) { const auto pc=Direct(name,target);return {0,pc!=0,handle,pc}; }
 return c9::proc::LookupProcedure(name,target,route,handle);
}
}  // namespace berberis::c10
