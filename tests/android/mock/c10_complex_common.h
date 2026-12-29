// SPDX-License-Identifier: Apache-2.0
// Test-only, ordinary public Vulkan pointed-to values and allocator callbacks.
// All storage belongs to the fixture. No driver, device or external resource.
#pragma once
#include "digitalis_ci_c10_common.h"
#include "digitalis_ci_remaining_callback_common.h"
#include <memory>
#include <limits>
namespace berberis::c10::complex {
template<class T, size_t N=3> struct Storage {
  uint64_t before[2]{0x198b3456789123efULL,0x362a5e67fedc9851ULL};
  std::array<T,N> data{};
  uint64_t after[2]{0x748f129abcd67305ULL,0xa2e90675c41b387fULL};
  void Guard(Words& w) const {w.insert(w.end(),{before[0],before[1],after[0],after[1]});}
};
class Arena {
  struct Base {
    virtual ~Base()=default;
    virtual void Guard(Words&)const=0;
  };
  template<class T,size_t N> struct Cell final:Base {
    Storage<T,N> memory{};
    void Guard(Words& w)const override {memory.Guard(w);}
  };
  std::vector<std::unique_ptr<Base>> cells_;
 public:
  template<class T,size_t N=3> T* Make() {
    auto cell=std::make_unique<Cell<T,N>>();
    auto* p=cell->memory.data.data();
    cells_.push_back(std::move(cell));
    return p;
  }
  void Guard(Words& w)const {
    w.push_back(cells_.size());
    for(const auto& cell:cells_)cell->Guard(w);
  }
};
struct Context {
  Pattern values;
  unsigned variation;
  Arena* arena;
};
template<class T> struct CFields {
  static void Fill(T& x,Context p,unsigned& slot){Scalar(x,p.values,slot);}
  static void Read(const T& x,Words& w){w.push_back(Bits(x));}
  static void Header(const T&,Words&){}
};
inline unsigned Extent(uint64_t n) {
  // Do not follow an unexpected length; only our bounded ordinary storage
  // is part of the test. The changed length itself remains in the receipt.
  return n<=3?static_cast<unsigned>(n):4u;
}
inline void Text(char* out,Context p,unsigned& slot) {
  const unsigned length=6+p.values.seed;
  for(unsigned i=0;i<16;++i) {
    out[i]=i<length?static_cast<char>('a'+(slot+i+3*p.values.seed)%26):0;
  }
  ++slot;
}
inline void ReadText(const char* x,Words& w) {
  w.push_back(x!=nullptr);
  if(!x)return;
  // A normal terminated source string is supplied. Stop at its terminator
  // or at our complete bounded owned-text capacity.
  for(unsigned i=0;i<16;++i) {
    const auto c=static_cast<unsigned char>(x[i]);
    w.push_back(c);
    if(c==0)return;
  }
}
template<class T,class Fill> T* OwnedArray(Context p,unsigned n,unsigned& slot,Fill fill) {
  if(!n)return nullptr;
  if(!p.arena || n>3){ADD_FAILURE()<<"Ordinary input extent is not owned";return nullptr;}
  auto* a=p.arena->Make<T>();
  for(unsigned i=0;i<3;++i)fill(a[i],slot);
  return a;
}
template<class T,class Read> void ReadArray(const T* p,unsigned n,Words& w,Read read) {
  w.insert(w.end(),{p!=nullptr,n});
  if(p&&n<=3)for(unsigned j=0;j<n;++j)read(p[j],w);
}
inline const char* OwnedText(Context p,unsigned& slot) {
  if(!p.arena){ADD_FAILURE()<<"Ordinary text storage missing";return nullptr;}
  auto* s=p.arena->Make<char,16>();Text(s,p,slot);return s;
}
inline const char* const* OwnedTextArray(Context p,unsigned n,unsigned& slot) {
  if(!n)return nullptr;
  if(!p.arena || n>3){ADD_FAILURE()<<"Ordinary string array storage missing";return nullptr;}
  auto* a=p.arena->Make<const char*>();
  for(unsigned i=0;i<3;++i)a[i]=OwnedText(p,slot);
  return a;
}
inline void ReadTextArray(const char* const* p,unsigned n,Words& w) {
  w.insert(w.end(),{p!=nullptr,n});
  if(p&&n<=3)for(unsigned j=0;j<n;++j)ReadText(p[j],w);
}

class AllocatorFixture {
  using AF=::PFN_vkAllocationFunction;
  using RF=::PFN_vkReallocationFunction;
  using FF=::PFN_vkFreeFunction;
  using IF=::PFN_vkInternalAllocationNotification;
  static_assert(std::is_same_v<IF,::PFN_vkInternalFreeNotification>);
  alignas(128) std::array<std::array<unsigned char,256>,4> storage_{};
  CallbackRecord* cookie_=nullptr;
  unsigned seed_=0;
  size_t Size()const{return seed_?128u:64u;}
  size_t Align()const{return seed_?16u:8u;}
  ::VkSystemAllocationScope Scope()const {
    return seed_?::VK_SYSTEM_ALLOCATION_SCOPE_OBJECT : ::VK_SYSTEM_ALLOCATION_SCOPE_COMMAND;
  }
  void Reset(uintptr_t result){*cookie_={};cookie_->result=result;}
  void Actual(Words& w,uintptr_t result)const {
    w.insert(w.end(),std::begin(cookie_->args),std::end(cookie_->args));
    w.insert(w.end(),{cookie_->calls,result,cookie_->function_id});
  }
  static void ExpectedRecord(Words& w,std::initializer_list<uint64_t> args,uintptr_t result,uint16_t id) {
    const auto start=w.size();w.insert(w.end(),args);w.resize(start+8,0);w.insert(w.end(),{1,result,id});
  }
 public:
  ::VkAllocationCallbacks value{};
  bool Init() {
    ResetOrdinaryCallbacks(0);
    cookie_=NewCallbackRecord<void>(0);
    if(!cookie_)return false;
    value={cookie_,
      reinterpret_cast<AF>(MakeOrdinaryRecorder<0,void*,void*,size_t,size_t,::VkSystemAllocationScope>(0x501)),
      reinterpret_cast<RF>(MakeOrdinaryRecorder<0,void*,void*,void*,size_t,size_t,::VkSystemAllocationScope>(0x502)),
      reinterpret_cast<FF>(MakeOrdinaryRecorder<0,void,void*,void*>(0x503)),
      reinterpret_cast<IF>(MakeOrdinaryRecorder<0,void,void*,size_t,::VkInternalAllocationType,::VkSystemAllocationScope>(0x504)),
      reinterpret_cast<IF>(MakeOrdinaryRecorder<0,void,void*,size_t,::VkInternalAllocationType,::VkSystemAllocationScope>(0x505))};
    return value.pfnAllocation&&value.pfnReallocation&&value.pfnFree&&
           value.pfnInternalAllocation&&value.pfnInternalFree;
  }
  void Seed(unsigned seed){seed_=seed;}
  static void ReadGuest(const ::VkAllocationCallbacks& cb,Words& w) {
    w.insert(w.end(),{Bits(cb.pUserData),Bits(cb.pfnAllocation),Bits(cb.pfnReallocation),
      Bits(cb.pfnFree),Bits(cb.pfnInternalAllocation),Bits(cb.pfnInternalFree)});
  }
  void Expected(Words& w)const {
    const auto p=Bits(cookie_);
    w.insert(w.end(),{1,p,1,1,1,1,1});
    ExpectedRecord(w,{p,Size(),Align(),Bits(Scope())},Bits(storage_[0].data()),0x501);
    ExpectedRecord(w,{p,Bits(storage_[2].data()),Size()+16,Align(),Bits(Scope())},Bits(storage_[1].data()),0x502);
    ExpectedRecord(w,{p,Bits(storage_[3].data())},0,0x503);
    ExpectedRecord(w,{p,Size(),Bits(::VK_INTERNAL_ALLOCATION_TYPE_EXECUTABLE),Bits(Scope())},0,0x504);
    ExpectedRecord(w,{p,Size()+16,Bits(::VK_INTERNAL_ALLOCATION_TYPE_EXECUTABLE),Bits(Scope())},0,0x505);
  }
  void Fire(const ::VkAllocationCallbacks* cb,Words& w) {
    w.push_back(cb!=nullptr);
    if(!cb)return;
    w.insert(w.end(),{Bits(cb->pUserData),cb->pfnAllocation!=nullptr,cb->pfnReallocation!=nullptr,
      cb->pfnFree!=nullptr,cb->pfnInternalAllocation!=nullptr,cb->pfnInternalFree!=nullptr});
    if(cb->pUserData!=cookie_||!cb->pfnAllocation||!cb->pfnReallocation||!cb->pfnFree||
       !cb->pfnInternalAllocation||!cb->pfnInternalFree)return;
    // Small ordinary sizes, valid power-of-two alignments, owned pointers.
    // These are notifications/ABI calls, not actual GPU allocations.
    Reset(Bits(storage_[0].data()));
    auto r0=cb->pfnAllocation(cookie_,Size(),Align(),Scope());Actual(w,Bits(r0));
    Reset(Bits(storage_[1].data()));
    auto r1=cb->pfnReallocation(cookie_,storage_[2].data(),Size()+16,Align(),Scope());Actual(w,Bits(r1));
    Reset(0);cb->pfnFree(cookie_,storage_[3].data());Actual(w,0);
    Reset(0);cb->pfnInternalAllocation(cookie_,Size(),::VK_INTERNAL_ALLOCATION_TYPE_EXECUTABLE,Scope());Actual(w,0);
    Reset(0);cb->pfnInternalFree(cookie_,Size()+16,::VK_INTERNAL_ALLOCATION_TYPE_EXECUTABLE,Scope());Actual(w,0);
  }
};
}  // namespace berberis::c10::complex
