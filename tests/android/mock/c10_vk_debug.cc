// SPDX-License-Identifier: Apache-2.0
#include "digitalis_ci_c10_complex_common.h"
namespace berberis::c10 {
namespace {
using complex::AllocatorFixture;
AllocatorFixture allocator;
alignas(16) std::array<std::array<unsigned char,128>,8> owned{};
unsigned seed=0,calls=0,destroyed=0,delivered=0;
Words host,cleanup;
CallbackRecord* report_cookie;
struct PayloadRecord {
  uint64_t args[16],calls,result,function_id;
};
static_assert(offsetof(PayloadRecord,calls)==128);
static_assert(offsetof(PayloadRecord,result)==136);
static_assert(offsetof(PayloadRecord,function_id)==144);
PayloadRecord* utils_cookie;
std::array<::PFN_vkDebugReportCallbackEXT,2> report_active{};
std::array<::PFN_vkDebugUtilsMessengerCallbackEXT,2> utils_active{};
const char* IdText(){return seed?"id02":"id01";}
const char* MsgText(){return seed?"msg2":"msg1";}
uint32_t Four(const char* x){uint32_t result;std::memcpy(&result,x,4);return result;}
::VkInstance Instance(){return reinterpret_cast<::VkInstance>(owned[seed].data());}
template<class H> H Handle(unsigned n){return reinterpret_cast<H>(owned[2+n].data());}
::VkDebugReportFlagsEXT ReportFlags(){return seed?::VK_DEBUG_REPORT_ERROR_BIT_EXT : ::VK_DEBUG_REPORT_WARNING_BIT_EXT;}
::VkDebugUtilsMessageSeverityFlagBitsEXT Severity(){return seed?::VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT : ::VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;}
::VkDebugUtilsMessageTypeFlagsEXT Types(){return ::VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT;}
GuestAddr MakeUtilsRecorder() {
  // Standard guest stores and loads of the explicitly provided public
  // callback data object. No unknown pointers, target code or memory scans.
  // Read only valid ordinary fields supplied by FakeUtils.
  using D=::VkDebugUtilsMessengerCallbackDataEXT;
  static_assert(offsetof(D,sType)%4==0&&offsetof(D,pNext)%8==0);
  uint32_t code[64]{};unsigned n=0;
  auto put=[&](uint32_t word){code[n++]=word;};
  auto str=[&](unsigned slot,unsigned reg,bool wide){
    put((wide?0xf9000000u:0xb9000000u)|((slot*(wide?1:2))<<10)|(3u<<5)|reg);
  };
  auto load=[&](size_t offset,bool wide){
    put((wide?0xf9400009u:0xb9400009u)|(static_cast<uint32_t>(offset/(wide?8:4))<<10)|(2u<<5));
  };
  auto field=[&](unsigned slot,size_t offset,bool wide){load(offset,wide);str(slot,9,wide);};
  auto text=[&](unsigned slot,size_t offset){
    load(offset,true);put(0xb9400129u);str(slot,9,false); // first four known supplied ASCII bytes
  };
  str(0,0,false);str(1,1,false);str(2,2,true);str(3,3,true);
  field(4,offsetof(D,sType),false);field(5,offsetof(D,pNext),true);
  field(6,offsetof(D,flags),false);text(7,offsetof(D,pMessageIdName));
  field(8,offsetof(D,messageIdNumber),false);text(9,offsetof(D,pMessage));
  field(10,offsetof(D,queueLabelCount),false);field(11,offsetof(D,pQueueLabels),true);
  field(12,offsetof(D,cmdBufLabelCount),false);field(13,offsetof(D,pCmdBufLabels),true);
  field(14,offsetof(D,objectCount),false);field(15,offsetof(D,pObjects),true);
  put(0xf9400009u|(16u<<10)|(3u<<5));put(0x91000529u);str(16,9,true);
  put(0xd2800009u|(0x801u<<5));str(18,9,true);
  put(0xf9400000u|(17u<<10)|(3u<<5));put(0xd65f03c0u);
  return MakeGuestExecRegion<uint32_t>(code);
}
void FireReport(unsigned slot) {
  if(!report_active[slot])return;
  ++delivered;*report_cookie={};report_cookie->result=seed?1:0;
  auto ret=report_active[slot](ReportFlags(),::VK_DEBUG_REPORT_OBJECT_TYPE_BUFFER_EXT,
      Bits(owned[4].data()),seed?19u:7u,seed?27:13,IdText(),MsgText(),report_cookie);
  host.insert(host.end(),std::begin(report_cookie->args),std::end(report_cookie->args));
  host.insert(host.end(),{report_cookie->calls,Bits(ret),report_cookie->function_id});
}
void ExpectedReport(Words& w) {
  w.insert(w.end(),{Bits(ReportFlags()),::VK_DEBUG_REPORT_OBJECT_TYPE_BUFFER_EXT,Bits(owned[4].data()),
      seed?19u:7u,seed?27u:13u,Bits(IdText()),Bits(MsgText()),Bits(report_cookie),
      1,seed?1u:0u,0x802});
}
void FireUtils(unsigned slot) {
  if(!utils_active[slot])return;
  ++delivered;*utils_cookie={};utils_cookie->result=seed?1:0;
  ::VkDebugUtilsMessengerCallbackDataEXT data{};
  data.sType=::VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CALLBACK_DATA_EXT;
  data.pMessageIdName=IdText();data.messageIdNumber=seed?31:11;data.pMessage=MsgText();
  auto ret=utils_active[slot](Severity(),Types(),&data,utils_cookie);
  for(unsigned i=0;i<16;++i)host.push_back(i==2?utils_cookie->args[i]!=0:utils_cookie->args[i]);
  host.insert(host.end(),{utils_cookie->calls,Bits(ret),utils_cookie->function_id});
}
void ExpectedUtils(Words& w) {
  w.insert(w.end(),{Bits(Severity()),Bits(Types()),1,Bits(utils_cookie),
      ::VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CALLBACK_DATA_EXT,0,0,Four(IdText()),
      seed?31u:11u,Four(MsgText()),0,0,0,0,0,0,1,seed?1u:0u,0x801});
}
::VkResult FakeReport(::VkInstance instance,const ::VkDebugReportCallbackCreateInfoEXT* info,
    const ::VkAllocationCallbacks* cb,::VkDebugReportCallbackEXT* out) {
  ++calls;host={calls==1?1u:calls}; // appended below through separate recording
  // The Check captures each invocation independently.
  host.insert(host.end(),{Bits(instance),info!=nullptr,out!=nullptr});
  if(info)host.insert(host.end(),{Bits(info->sType),info->pNext!=nullptr,Bits(info->flags),
                                    info->pfnCallback!=nullptr,Bits(info->pUserData)});
  allocator.Fire(cb,host);
  if(info&&info->pUserData==report_cookie&&calls<=2){
    report_active[calls-1]=info->pfnCallback;FireReport(calls-1);
  }
  if(out&&calls<=2)*out=Handle<::VkDebugReportCallbackEXT>(calls-1);
  return ::VK_SUCCESS;
}
::VkResult FakeUtils(::VkInstance instance,const ::VkDebugUtilsMessengerCreateInfoEXT* info,
    const ::VkAllocationCallbacks* cb,::VkDebugUtilsMessengerEXT* out) {
  ++calls;host={calls,Bits(instance),info!=nullptr,out!=nullptr};
  if(info)host.insert(host.end(),{Bits(info->sType),info->pNext!=nullptr,Bits(info->flags),Bits(info->messageSeverity),
                                  Bits(info->messageType),info->pfnUserCallback!=nullptr,Bits(info->pUserData)});
  allocator.Fire(cb,host);
  if(info&&info->pUserData==utils_cookie&&calls<=2){utils_active[calls-1]=info->pfnUserCallback;FireUtils(calls-1);}
  if(out&&calls<=2)*out=Handle<::VkDebugUtilsMessengerEXT>(calls-1);
  return ::VK_SUCCESS;
}
void FakeDestroyReport(::VkInstance instance,::VkDebugReportCallbackEXT h,const ::VkAllocationCallbacks* cb) {
  ++destroyed;cleanup.insert(cleanup.end(),{destroyed,Bits(instance),Bits(h),cb!=nullptr});
  for(unsigned n=0;n<2;++n)if(h==Handle<::VkDebugReportCallbackEXT>(n))report_active[n]=nullptr;
}
void FakeDestroyUtils(::VkInstance instance,::VkDebugUtilsMessengerEXT h,const ::VkAllocationCallbacks* cb) {
  ++destroyed;cleanup.insert(cleanup.end(),{destroyed,Bits(instance),Bits(h),cb!=nullptr});
  for(unsigned n=0;n<2;++n)if(h==Handle<::VkDebugUtilsMessengerEXT>(n))utils_active[n]=nullptr;
}
void Check(bool utils,const char* key) {
  InitBerberis();ASSERT_TRUE(allocator.Init());
  report_cookie=NewCallbackRecord<void>(0);ASSERT_NE(report_cookie,nullptr);
  utils_cookie=static_cast<PayloadRecord*>(MmapForGuest(nullptr,sizeof(PayloadRecord),PROT_READ|PROT_WRITE,
                                                           MAP_PRIVATE|MAP_ANONYMOUS,-1,0));
  ASSERT_NE(utils_cookie,nullptr);ASSERT_NE(static_cast<void*>(utils_cookie),MAP_FAILED);
  auto report_pc=MakeOrdinaryRecorder<7,::VkBool32,::VkDebugReportFlagsEXT,::VkDebugReportObjectTypeEXT,
                                     uint64_t,size_t,int32_t,const char*,const char*,void*>(0x802);
  auto utils_pc=MakeUtilsRecorder();
  for(seed=0;seed<2;++seed) {
    calls=destroyed=delivered=0;host.clear();cleanup.clear();report_active.fill(nullptr);utils_active.fill(nullptr);
    allocator.Seed(seed);
    auto target=utils?Bits(&FakeUtils):Bits(&FakeReport);
    auto lookup=Lookup(utils?"vkCreateDebugUtilsMessengerEXT":"vkCreateDebugReportCallbackEXT",target,Route::Instance,Bits(Instance()),false);
    auto destroy_target=utils?Bits(&FakeDestroyUtils):Bits(&FakeDestroyReport);
    auto removal=Lookup(utils?"vkDestroyDebugUtilsMessengerEXT":"vkDestroyDebugReportCallbackEXT",destroy_target,Route::Instance,Bits(Instance()),false);
    Words want,got,entries,want_entries,after,want_after,first;
    bool entered=true;
    std::array<uintptr_t,2> result_handles{};
    for(unsigned n=0;n<2;++n) {
      ::VkDebugReportCallbackCreateInfoEXT report{};::VkDebugUtilsMessengerCreateInfoEXT messenger{};
      report.sType=::VK_STRUCTURE_TYPE_DEBUG_REPORT_CALLBACK_CREATE_INFO_EXT;
      report.flags=ReportFlags();report.pfnCallback=reinterpret_cast<::PFN_vkDebugReportCallbackEXT>(report_pc);
      report.pUserData=report_cookie;
      messenger.sType=::VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
      messenger.messageSeverity=Severity();messenger.messageType=Types();
      messenger.pfnUserCallback=reinterpret_cast<::PFN_vkDebugUtilsMessengerCallbackEXT>(utils_pc);messenger.pUserData=utils_cookie;
      Block<::VkDebugReportCallbackEXT> r_out{};Block<::VkDebugUtilsMessengerEXT> u_out{};
      Frame frame;frame.Put(Instance());
      if(utils)frame.Put(&messenger);else frame.Put(&report);
      frame.Put(&allocator.value);if(utils)frame.Put(&u_out.data[0]);else frame.Put(&r_out.data[0]);
      entered=(lookup.pc==target&&frame.Invoke(lookup.pc))&&entered;
      if(n==0)first=frame.entry;
      Append(entries,frame.entry);Append(want_entries,Frame::ExpectedEntry());
      want.insert(want.end(),{n+1,Bits(Instance()),1,1});
      if(utils)want.insert(want.end(),{Bits(messenger.sType),0,0,Bits(Severity()),Bits(Types()),1,Bits(utils_cookie)});
      else want.insert(want.end(),{Bits(report.sType),0,Bits(ReportFlags()),1,Bits(report_cookie)});
      allocator.Expected(want);if(utils)ExpectedUtils(want);else ExpectedReport(want);
      Append(got,host);
      auto expected_handle=utils?Bits(Handle<::VkDebugUtilsMessengerEXT>(n)):Bits(Handle<::VkDebugReportCallbackEXT>(n));
      result_handles[n]=utils?Bits(u_out.data[0]):Bits(r_out.data[0]);
      want_after.insert(want_after.end(),{0,expected_handle});after.insert(after.end(),{frame.Result<::VkResult>(),result_handles[n]});
      Block<::VkDebugReportCallbackEXT> rg{};Block<::VkDebugUtilsMessengerEXT> ug{};
      if(utils){ug.Guard(want_after);u_out.Guard(after);}else{rg.Guard(want_after);r_out.Guard(after);}
    }
    for(unsigned n=0;n<2;++n) {
      Frame frame;frame.Put(Instance());frame.Put(result_handles[n]);frame.Put(&allocator.value);
      bool removed=removal.pc==destroy_target&&frame.Invoke(removal.pc);
      Append(entries,frame.entry);Append(want_entries,Frame::ExpectedEntry());
      want_after.push_back(1);after.push_back(removed);
      want_after.insert(want_after.end(),{n+1,Bits(Instance()),utils?Bits(Handle<::VkDebugUtilsMessengerEXT>(n)):Bits(Handle<::VkDebugReportCallbackEXT>(n)),1});
    }
    Append(after,cleanup);
    // Compare cleanup in the same order as the actual two removals.
    // Rebuild the expected tail as two invoked flags then actual cleanup rows.
    const size_t tail=want_after.size()-10;Words ordered(want_after.begin(),want_after.begin()+tail);
    ordered.insert(ordered.end(),{1,1});for(unsigned n=0;n<2;++n)
      ordered.insert(ordered.end(),{n+1,Bits(Instance()),utils?Bits(Handle<::VkDebugUtilsMessengerEXT>(n)):Bits(Handle<::VkDebugReportCallbackEXT>(n)),1});
    // A dispatch opportunity after normal destruction cannot call a stale target.
    for(unsigned n=0;n<2;++n){if(utils)FireUtils(n);else FireReport(n);}
    ordered.insert(ordered.end(),{2,0});after.insert(after.end(),{delivered,utils?(utils_active[0]||utils_active[1]):(report_active[0]||report_active[1])});
    Words e{1,1,Bits(Instance()),target,1};Append(e,Frame::ExpectedEntry());e.push_back(0);
    e.push_back(want.size());Append(e,want);Append(e,want_entries);Append(e,ordered);
    Words a{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,entered};Append(a,first);a.push_back(0);
    a.push_back(got.size());Append(a,got);Append(a,entries);Append(a,after);
    Receipt(key,seed,e,a);
  }
}
}
class DISABLED_DigitalisC10vkdebug:public TranslationTest {};
TEST_F(DISABLED_DigitalisC10vkdebug,report){Check(false,"proc:vulkan:vkCreateDebugReportCallbackEXT");}
TEST_F(DISABLED_DigitalisC10vkdebug,utils){Check(true,"proc:vulkan:vkCreateDebugUtilsMessengerEXT");}
} // namespace berberis::c10
