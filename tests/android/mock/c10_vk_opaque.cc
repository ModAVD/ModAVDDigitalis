// SPDX-License-Identifier: Apache-2.0
// Local ordinary-ABI fixtures. Opaque handles are owned test tokens;
// descriptor bytes are a local mock contract, not actual GPU data.
#include "digitalis_ci_c10_complex_common.h"
namespace berberis::c10 {
namespace {
using complex::Storage;
unsigned seed=0,variant=0,calls=0;
Words observed;
alignas(64) std::array<std::array<unsigned char,128>,16> tokens{};
template<class H> H Token(unsigned i){return reinterpret_cast<H>(tokens.at(i).data());}
::VkDevice Device(){return Token<::VkDevice>(seed);}
size_t ByteCount(){return seed?32u:16u;}
void FillBytes(uint8_t* out){for(size_t i=0;i<ByteCount();++i)out[i]=static_cast<uint8_t>(0x31+seed*19+i);}
template<class T> void Header(const T& t,Words& w){w.insert(w.end(),{Bits(t.sType),t.pNext!=nullptr});}
template<class T,void(*Read)(const T&,Words&)>
::VkResult FakeOpaque(::VkDevice device,const T* info,void* out){
  ++calls;observed={calls,Bits(device),info!=nullptr,out!=nullptr};
  if(info)Read(*info,observed);
  if(out)FillBytes(static_cast<uint8_t*>(out));
  return ::VK_SUCCESS;
}
template<class T,void(*Init)(T&),void(*Read)(const T&,Words&)>
void CheckOpaque(const char* key,const char* name){
  InitBerberis();
  for(seed=0;seed<2;++seed){
    calls=0;observed.clear();
    T in{};Init(in);
    Storage<uint8_t,40> out{},expected{};FillBytes(expected.data.data());
    auto target=Bits(&FakeOpaque<T,Read>),handle=Bits(Device());
    auto lookup=Lookup(name,target,Route::Device,handle,false);
    Frame frame;frame.Put(Device());frame.Put(&in);frame.Put(out.data.data());
    Words want{1,handle,1,1};Read(in,want);
    bool entered=lookup.pc==target&&frame.Invoke(lookup.pc);
    Words e{1,1,handle,target,1};Append(e,Frame::ExpectedEntry());e.push_back(0);e.push_back(want.size());Append(e,want);
    Words a{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,entered};Append(a,frame.entry);a.push_back(frame.Result<::VkResult>());a.push_back(observed.size());Append(a,observed);
    for(auto byte:expected.data)e.push_back(byte);for(auto byte:out.data)a.push_back(byte);
    expected.Guard(e);out.Guard(a);
    Receipt(key,seed,e,a);
  }
}
void InitAccelerationStructure(::VkAccelerationStructureCaptureDescriptorDataInfoEXT& x){x.sType=::VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CAPTURE_DESCRIPTOR_DATA_INFO_EXT;if(seed)x.accelerationStructureNV=Token<::VkAccelerationStructureNV>(4);else x.accelerationStructure=Token<::VkAccelerationStructureKHR>(2);}
void ReadAccelerationStructure(const ::VkAccelerationStructureCaptureDescriptorDataInfoEXT& x,Words& w){Header(x,w);w.insert(w.end(),{Bits(x.accelerationStructure),Bits(x.accelerationStructureNV)});}
void InitBuffer(::VkBufferCaptureDescriptorDataInfoEXT& x){x.sType=::VK_STRUCTURE_TYPE_BUFFER_CAPTURE_DESCRIPTOR_DATA_INFO_EXT;x.buffer=Token<::VkBuffer>(2+seed);}
void ReadBuffer(const ::VkBufferCaptureDescriptorDataInfoEXT& x,Words& w){Header(x,w);w.push_back(Bits(x.buffer));}
void InitImage(::VkImageCaptureDescriptorDataInfoEXT& x){x.sType=::VK_STRUCTURE_TYPE_IMAGE_CAPTURE_DESCRIPTOR_DATA_INFO_EXT;x.image=Token<::VkImage>(2+seed);}
void ReadImage(const ::VkImageCaptureDescriptorDataInfoEXT& x,Words& w){Header(x,w);w.push_back(Bits(x.image));}
void InitImageView(::VkImageViewCaptureDescriptorDataInfoEXT& x){x.sType=::VK_STRUCTURE_TYPE_IMAGE_VIEW_CAPTURE_DESCRIPTOR_DATA_INFO_EXT;x.imageView=Token<::VkImageView>(2+seed);}
void ReadImageView(const ::VkImageViewCaptureDescriptorDataInfoEXT& x,Words& w){Header(x,w);w.push_back(Bits(x.imageView));}
void InitSampler(::VkSamplerCaptureDescriptorDataInfoEXT& x){x.sType=::VK_STRUCTURE_TYPE_SAMPLER_CAPTURE_DESCRIPTOR_DATA_INFO_EXT;x.sampler=Token<::VkSampler>(2+seed);}
void ReadSampler(const ::VkSamplerCaptureDescriptorDataInfoEXT& x,Words& w){Header(x,w);w.push_back(Bits(x.sampler));}
void InitTensor(::VkTensorCaptureDescriptorDataInfoARM& x){x.sType=::VK_STRUCTURE_TYPE_TENSOR_CAPTURE_DESCRIPTOR_DATA_INFO_ARM;x.tensor=Token<::VkTensorARM>(2+seed);}
void ReadTensor(const ::VkTensorCaptureDescriptorDataInfoARM& x,Words& w){Header(x,w);w.push_back(Bits(x.tensor));}
void InitTensorView(::VkTensorViewCaptureDescriptorDataInfoARM& x){x.sType=::VK_STRUCTURE_TYPE_TENSOR_VIEW_CAPTURE_DESCRIPTOR_DATA_INFO_ARM;x.tensorView=Token<::VkTensorViewARM>(2+seed);}
void ReadTensorView(const ::VkTensorViewCaptureDescriptorDataInfoARM& x,Words& w){Header(x,w);w.push_back(Bits(x.tensorView));}
void FakeQueue(::VkExternalComputeQueueNV queue,::VkExternalComputeQueueDataParamsNV* params,void* output){
  ++calls;observed={calls,Bits(queue),params!=nullptr,output!=nullptr};
  if(params){Header(*params,observed);observed.push_back(params->deviceIndex);}
  if(output)FillBytes(static_cast<uint8_t*>(output));
}
void CheckQueue(){
  InitBerberis();
  for(seed=0;seed<2;++seed){
    observed.clear();calls=0;
    ::VkExternalComputeQueueDataParamsNV params{};params.sType=::VK_STRUCTURE_TYPE_EXTERNAL_COMPUTE_QUEUE_DATA_PARAMS_NV;params.deviceIndex=seed;
    Storage<uint8_t,40> out{},expected{};FillBytes(expected.data.data());
    auto queue=Token<::VkExternalComputeQueueNV>(2+seed);auto target=Bits(&FakeQueue),handle=Bits(Device());
    auto lookup=Lookup("vkGetExternalComputeQueueDataNV",target,Route::Device,handle,false);
    Frame frame;frame.Put(queue);frame.Put(&params);frame.Put(out.data.data());
    Words want{1,Bits(queue),1,1,Bits(params.sType),0,seed};
    bool entered=lookup.pc==target&&frame.Invoke(lookup.pc);
    Words e{1,1,handle,target,1};Append(e,Frame::ExpectedEntry());e.push_back(0);e.push_back(want.size());Append(e,want);
    Words a{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,entered};Append(a,frame.entry);a.push_back(0);a.push_back(observed.size());Append(a,observed);
    e.insert(e.end(),{::VK_STRUCTURE_TYPE_EXTERNAL_COMPUTE_QUEUE_DATA_PARAMS_NV,0,seed});
    Header(params,a);a.push_back(params.deviceIndex);
    for(auto byte:expected.data)e.push_back(byte);for(auto byte:out.data)a.push_back(byte);
    expected.Guard(e);out.Guard(a);
    Receipt("proc:vulkan:vkGetExternalComputeQueueDataNV",seed,e,a);
  }
}
// An ordinary mock kernel signature with three small scalar parameters.
// No module, executable bytes, actual CUDA function or GPU launch.
std::array<uint32_t,3> scalar_values{};
std::array<const void*,3> scalar_params{};
template<class T> void ReadLaunch(const T& x,Words& w){
  Header(x,w);
  w.insert(w.end(),{Bits(x.function),x.gridDimX,x.gridDimY,x.gridDimZ,x.blockDimX,x.blockDimY,x.blockDimZ,x.sharedMemBytes,x.paramCount,x.pParams!=nullptr,x.extraCount,x.pExtras!=nullptr});
  if(x.paramCount<=scalar_params.size()&&x.pParams){
    for(size_t i=0;i<x.paramCount;++i){
      // These opaque argument pointers may only refer to the scalar
      // fixture's owned storage. Compare without reading other memory.
      const bool own=x.pParams[i]==&scalar_values[i];w.push_back(own);
      if(own)w.push_back(scalar_values[i]);
    }
  }
}
template<class T> void FakeLaunch(::VkCommandBuffer cmd,const T* info){
  ++calls;observed={calls,Bits(cmd),info!=nullptr};if(info)ReadLaunch(*info,observed);
}
template<class T,::VkStructureType ST> void CheckLaunch(const char* name,const char* key){
  InitBerberis();
  for(seed=0;seed<2;++seed)for(variant=0;variant<3;++variant){
    calls=0;observed.clear();
    for(unsigned i=0;i<3;++i){scalar_values[i]=0x1234+seed*100+i*19;scalar_params[i]=&scalar_values[i];}
    T info{};info.sType=ST;info.function=Token<decltype(info.function)>(2+seed);
    info.gridDimX=2+seed;info.gridDimY=3+seed;info.gridDimZ=4+seed;
    info.blockDimX=5+seed;info.blockDimY=6+seed;info.blockDimZ=7+seed;
    info.sharedMemBytes=seed?64:32;info.paramCount=variant==2?3:variant;info.pParams=info.paramCount?scalar_params.data():nullptr;
    auto cmd=Token<::VkCommandBuffer>(4+seed);auto target=Bits(&FakeLaunch<T>),handle=Bits(Device());
    auto lookup=Lookup(name,target,Route::Device,handle,false);
    Frame frame;frame.Put(cmd);frame.Put(&info);
    Words want{1,Bits(cmd),1};ReadLaunch(info,want);Words args;ReadLaunch(info,args);
    bool entered=lookup.pc==target&&frame.Invoke(lookup.pc);
    Words e{1,1,handle,target,1};Append(e,Frame::ExpectedEntry());e.push_back(0);e.push_back(want.size());Append(e,want);Append(e,args);
    Words a{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,entered};Append(a,frame.entry);a.push_back(0);a.push_back(observed.size());Append(a,observed);ReadLaunch(info,a);
    Receipt(key,seed*3+variant,e,a);
  }
}
}
TEST(DISABLED_DigitalisC10vko,accelerationstructure){CheckOpaque<::VkAccelerationStructureCaptureDescriptorDataInfoEXT,InitAccelerationStructure,ReadAccelerationStructure>("proc:vulkan:vkGetAccelerationStructureOpaqueCaptureDescriptorDataEXT","vkGetAccelerationStructureOpaqueCaptureDescriptorDataEXT");}
TEST(DISABLED_DigitalisC10vko,buffer){CheckOpaque<::VkBufferCaptureDescriptorDataInfoEXT,InitBuffer,ReadBuffer>("proc:vulkan:vkGetBufferOpaqueCaptureDescriptorDataEXT","vkGetBufferOpaqueCaptureDescriptorDataEXT");}
TEST(DISABLED_DigitalisC10vko,image){CheckOpaque<::VkImageCaptureDescriptorDataInfoEXT,InitImage,ReadImage>("proc:vulkan:vkGetImageOpaqueCaptureDescriptorDataEXT","vkGetImageOpaqueCaptureDescriptorDataEXT");}
TEST(DISABLED_DigitalisC10vko,imageview){CheckOpaque<::VkImageViewCaptureDescriptorDataInfoEXT,InitImageView,ReadImageView>("proc:vulkan:vkGetImageViewOpaqueCaptureDescriptorDataEXT","vkGetImageViewOpaqueCaptureDescriptorDataEXT");}
TEST(DISABLED_DigitalisC10vko,sampler){CheckOpaque<::VkSamplerCaptureDescriptorDataInfoEXT,InitSampler,ReadSampler>("proc:vulkan:vkGetSamplerOpaqueCaptureDescriptorDataEXT","vkGetSamplerOpaqueCaptureDescriptorDataEXT");}
TEST(DISABLED_DigitalisC10vko,tensor){CheckOpaque<::VkTensorCaptureDescriptorDataInfoARM,InitTensor,ReadTensor>("proc:vulkan:vkGetTensorOpaqueCaptureDescriptorDataARM","vkGetTensorOpaqueCaptureDescriptorDataARM");}
TEST(DISABLED_DigitalisC10vko,tensorview){CheckOpaque<::VkTensorViewCaptureDescriptorDataInfoARM,InitTensorView,ReadTensorView>("proc:vulkan:vkGetTensorViewOpaqueCaptureDescriptorDataARM","vkGetTensorViewOpaqueCaptureDescriptorDataARM");}
TEST(DISABLED_DigitalisC10vko,queue_data){CheckQueue();}
TEST(DISABLED_DigitalisC10vko,cu_launch){CheckLaunch<::VkCuLaunchInfoNVX,::VK_STRUCTURE_TYPE_CU_LAUNCH_INFO_NVX>("vkCmdCuLaunchKernelNVX","proc:vulkan:vkCmdCuLaunchKernelNVX");}
TEST(DISABLED_DigitalisC10vko,cuda_launch){CheckLaunch<::VkCudaLaunchInfoNV,::VK_STRUCTURE_TYPE_CUDA_LAUNCH_INFO_NV>("vkCmdCudaLaunchKernelNV","proc:vulkan:vkCmdCudaLaunchKernelNV");}
} // namespace berberis::c10

