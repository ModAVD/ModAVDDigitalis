// SPDX-License-Identifier: Apache-2.0
// Normal, explicit public discriminants and fixed ordinary data shapes.
// No real GPU operation is executed by these fake targets.
#pragma once
namespace berberis::c10::complex {
inline thread_local unsigned active_variant=0;
inline thread_local bool address_device=false;

// Clear unions are read only through the public active alternative used
// by this ordinary fixture. Their padding and inactive members are not read.
template<> struct CFields<::VkClearColorValue> {
  static void Fill(::VkClearColorValue& x,Context p,unsigned& slot) {
    switch(active_variant%3) {
      case 0: for(auto& q:x.float32)Scalar(q,p.values,slot);break;
      case 1: for(auto& q:x.int32)Scalar(q,p.values,slot);break;
      case 2: for(auto& q:x.uint32)Scalar(q,p.values,slot);break;
    }
  }
  static void Read(const ::VkClearColorValue& x,Words& w) {
    switch(active_variant%3) {
      case 0: for(auto q:x.float32)w.push_back(Bits(q));break;
      case 1: for(auto q:x.int32)w.push_back(Bits(q));break;
      case 2: for(auto q:x.uint32)w.push_back(Bits(q));break;
    }
  }
  static void Header(const ::VkClearColorValue&,Words&){}
};
template<> struct CFields<::VkClearValue> {
  static void Fill(::VkClearValue& x,Context p,unsigned& slot) {
    if(active_variant==3){Scalar(x.depthStencil.depth,p.values,slot);
                          Scalar(x.depthStencil.stencil,p.values,slot);}
    else CFields<::VkClearColorValue>::Fill(x.color,p,slot);
  }
  static void Read(const ::VkClearValue& x,Words& w) {
    if(active_variant==3)w.insert(w.end(),{Bits(x.depthStencil.depth),Bits(x.depthStencil.stencil)});
    else CFields<::VkClearColorValue>::Read(x.color,w);
  }
  static void Header(const ::VkClearValue&,Words&){}
};
template<class T> struct PublicAddressFields {
  static void Fill(T& x,Context p,unsigned& slot) {
    if(address_device) {
      // Only a value is transported by the local fake. It corresponds to
      // owned aligned storage; there is no device access or address probing.
      void* owned=nullptr;Scalar(owned,p.values,slot);
      x.deviceAddress=static_cast<::VkDeviceAddress>(Bits(owned));
    } else Scalar(x.hostAddress,p.values,slot);
  }
  static void Read(const T& x,Words& w) {
    w.push_back(address_device?Bits(x.deviceAddress):Bits(x.hostAddress));
  }
  static void Header(const T&,Words&){}
};
template<> struct CFields<::VkDeviceOrHostAddressKHR>:PublicAddressFields<::VkDeviceOrHostAddressKHR>{};
template<> struct CFields<::VkDeviceOrHostAddressConstKHR>:PublicAddressFields<::VkDeviceOrHostAddressConstKHR>{};
template<> struct CFields<::VkDeviceOrHostAddressConstAMDX>:PublicAddressFields<::VkDeviceOrHostAddressConstAMDX>{};

inline constexpr const char kOwnedText[4][16]={"fixture-one","fixture-two","returned-one","returned-two"};
inline const char* ReturnedText(Context p){return kOwnedText[p.values.seed+2*p.values.output];}
template<> struct CFields<::VkPerformanceValueINTEL> {
  static void Fill(::VkPerformanceValueINTEL& x,Context p,unsigned& slot) {
    switch(active_variant%5) {
      case 0:x.type=::VK_PERFORMANCE_VALUE_TYPE_UINT32_INTEL;Scalar(x.data.value32,p.values,slot);break;
      case 1:x.type=::VK_PERFORMANCE_VALUE_TYPE_UINT64_INTEL;Scalar(x.data.value64,p.values,slot);break;
      case 2:x.type=::VK_PERFORMANCE_VALUE_TYPE_FLOAT_INTEL;Scalar(x.data.valueFloat,p.values,slot);break;
      case 3:x.type=::VK_PERFORMANCE_VALUE_TYPE_BOOL_INTEL;Scalar(x.data.valueBool,p.values,slot,{0,1});break;
      case 4:x.type=::VK_PERFORMANCE_VALUE_TYPE_STRING_INTEL;x.data.valueString=ReturnedText(p);break;
    }
  }
  static void Read(const ::VkPerformanceValueINTEL& x,Words& w) {
    w.push_back(Bits(x.type));
    switch(x.type) {
      case ::VK_PERFORMANCE_VALUE_TYPE_UINT32_INTEL:w.push_back(Bits(x.data.value32));break;
      case ::VK_PERFORMANCE_VALUE_TYPE_UINT64_INTEL:w.push_back(Bits(x.data.value64));break;
      case ::VK_PERFORMANCE_VALUE_TYPE_FLOAT_INTEL:w.push_back(Bits(x.data.valueFloat));break;
      case ::VK_PERFORMANCE_VALUE_TYPE_BOOL_INTEL:w.push_back(Bits(x.data.valueBool));break;
      case ::VK_PERFORMANCE_VALUE_TYPE_STRING_INTEL:
        w.push_back(Bits(x.data.valueString));ReadText(x.data.valueString,w);break;
      default:break; // no read through an unrecognized alternative
    }
  }
  static void Header(const ::VkPerformanceValueINTEL&,Words&){}
};
template<> struct CFields<::VkPipelineExecutableStatisticKHR> {
  static void Fill(::VkPipelineExecutableStatisticKHR& x,Context p,unsigned& slot) {
    x.sType=::VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR;
    for(auto& q:x.name)Scalar(q,p.values,slot);x.name[std::size(x.name)-1]=0;
    for(auto& q:x.description)Scalar(q,p.values,slot);x.description[std::size(x.description)-1]=0;
    switch(active_variant%4) {
      case 0:x.format=::VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR;
             Scalar(x.value.b32,p.values,slot,{0,1});break;
      case 1:x.format=::VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR;
             Scalar(x.value.i64,p.values,slot);break;
      case 2:x.format=::VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR;
             Scalar(x.value.u64,p.values,slot);break;
      case 3:x.format=::VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_FLOAT64_KHR;
             Scalar(x.value.f64,p.values,slot);break;
    }
  }
  static void Read(const ::VkPipelineExecutableStatisticKHR& x,Words& w) {
    w.insert(w.end(),{Bits(x.sType),x.pNext!=nullptr});
    for(auto q:x.name)w.push_back(Bits(q));
    for(auto q:x.description)w.push_back(Bits(q));
    w.push_back(Bits(x.format));
    switch(x.format) {
      case ::VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR:w.push_back(Bits(x.value.b32));break;
      case ::VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR:w.push_back(Bits(x.value.i64));break;
      case ::VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR:w.push_back(Bits(x.value.u64));break;
      case ::VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_FLOAT64_KHR:w.push_back(Bits(x.value.f64));break;
      default:break;
    }
  }
  static void Header(const ::VkPipelineExecutableStatisticKHR& x,Words& w) {
    w.insert(w.end(),{Bits(x.sType),x.pNext!=nullptr});
  }
};

// Independent minimal public SPIR-V compute entry point "main". It computes
// nothing and is never executed; the two legal LocalSize variants exercise
// codeSize and every supplied 32-bit word, not an arbitrary unbounded blob.
inline constexpr uint32_t kShaderWords[]={
  0x07230203,0x00010000,0,5,0,
  0x00020011,1,
  0x0003000e,0,1,
  0x0005000f,5,3,0x6e69616d,0,
  0x00060010,3,17,1,1,1,
  0x00020013,1,
  0x00030021,2,1,
  0x00050036,1,3,0,2,
  0x000200f8,4,
  0x000100fd,0x00010038
};
inline const uint32_t* OwnedShader(Context p) {
  if(!p.arena){ADD_FAILURE()<<"Ordinary shader storage missing";return nullptr;}
  auto* dst=p.arena->Make<uint32_t,std::size(kShaderWords)>();
  std::copy(std::begin(kShaderWords),std::end(kShaderWords),dst);
  dst[18]=p.values.seed?2:1;
  return dst;
}
inline void ReadShader(const uint32_t* src,size_t size,Words& w) {
  w.insert(w.end(),{src!=nullptr,size});
  if(src&&size==sizeof(kShaderWords))for(size_t i=0;i<std::size(kShaderWords);++i)w.push_back(src[i]);
}
inline const uint8_t* VersionData(Context p,unsigned& slot) {
  if(!p.arena){ADD_FAILURE()<<"Ordinary version storage missing";return nullptr;}
  auto* dst=p.arena->Make<uint8_t,2*VK_UUID_SIZE>();
  for(unsigned i=0;i<2*VK_UUID_SIZE;++i)Scalar(dst[i],p.values,slot);
  return dst;
}
inline void ReadVersion(const uint8_t* src,Words& w) {
  w.insert(w.end(),{src!=nullptr,2*VK_UUID_SIZE});
  if(src)for(unsigned i=0;i<2*VK_UUID_SIZE;++i)w.push_back(src[i]);
}
inline unsigned MaskWords(::VkSampleCountFlagBits samples) {
  const auto n=static_cast<unsigned>(samples);
  return n==1||n==2||n==4||n==8||n==16||n==32?1u:n==64?2u:4u;
}
inline const ::VkSampleMask* SampleMask(Context p,::VkSampleCountFlagBits samples,unsigned& slot) {
  if(p.variation==0)return nullptr; // valid optional default
  const auto n=MaskWords(samples);
  return OwnedArray<::VkSampleMask>(p,n,slot,[&](auto& e,unsigned& cursor){Scalar(e,p.values,cursor);});
}

inline void PresentResults(const ::VkPresentInfoKHR& x,unsigned seed) {
  const unsigned n=Extent(x.swapchainCount);
  if(x.pResults&&n<=3)for(unsigned j=0;j<n;++j)
    x.pResults[j]=(j+seed)%2?::VK_SUBOPTIMAL_KHR : ::VK_SUCCESS;
}
}  // namespace berberis::c10::complex
