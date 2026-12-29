// SPDX-License-Identifier: Apache-2.0
#include "digitalis_ci_c10_complex_common.h"
namespace berberis::c10 {
namespace {
using complex::Storage;
using G=::VkAccelerationStructureGeometryKHR;
using I=::VkAccelerationStructureBuildGeometryInfoKHR;
using R=::VkAccelerationStructureBuildRangeInfoKHR;
using S=::VkAccelerationStructureBuildSizesInfoKHR;
unsigned seed=0,variant=0,operation=0,calls=0;
bool device_address=false;
Words host;
alignas(64) std::array<std::array<unsigned char,256>,32> tokens{};
std::array<std::array<float,12>,9> vertices{};
std::array<::VkAabbPositionsKHR,9> aabbs{};
alignas(16) std::array<::VkAccelerationStructureInstanceKHR,9> instances{};
template<class H> H Token(unsigned i){return reinterpret_cast<H>(tokens.at(i).data());}
::VkDevice Device(){return Token<::VkDevice>(seed);}
::VkCommandBuffer Command(){return Token<::VkCommandBuffer>(2+seed);}
::VkDeviceOrHostAddressConstKHR Address(const void* ptr) {
  ::VkDeviceOrHostAddressConstKHR a{};
  if(device_address)a.deviceAddress=Bits(ptr);else a.hostAddress=ptr;
  return a;
}
::VkDeviceOrHostAddressKHR Writable(void* ptr) {
  ::VkDeviceOrHostAddressKHR a{};
  if(device_address)a.deviceAddress=Bits(ptr);else a.hostAddress=ptr;
  return a;
}
template<class T>uint64_t AddressWord(const T& a){return device_address?Bits(a.deviceAddress):Bits(a.hostAddress);}
unsigned GeometryCount(){return variant==1?2u:1u;}
unsigned InfoCount(){return operation==3?1u:variant+1;}
void FillGeometry(G& g,unsigned index) {
  g={};g.sType=::VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
  g.flags=seed?::VK_GEOMETRY_OPAQUE_BIT_KHR:0;
  if(variant==0) {
    // One ordinary triangle from valid local vertices. The GPU-address
    // arm is only a symbolic owned address in these local fake calls.
    vertices[index]={0,0,0,1.0f+seed,0,0,0,1.0f,0,0,0,1};
    g.geometryType=::VK_GEOMETRY_TYPE_TRIANGLES_KHR;auto& x=g.geometry.triangles;
    x.sType=::VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
    x.vertexFormat=::VK_FORMAT_R32G32B32_SFLOAT;x.vertexData=Address(vertices[index].data());
    x.vertexStride=3*sizeof(float);x.maxVertex=2;x.indexType=::VK_INDEX_TYPE_NONE_KHR;
    x.indexData=Address(nullptr);x.transformData=Address(nullptr);
  } else if(variant==1) {
    aabbs[index]={0,0,0,1.0f+seed,1,1};
    g.geometryType=::VK_GEOMETRY_TYPE_AABBS_KHR;auto& x=g.geometry.aabbs;
    x.sType=::VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR;
    x.data=Address(&aabbs[index]);x.stride=sizeof(::VkAabbPositionsKHR);
  } else {
    auto& inst=instances[index];inst={};
    inst.transform.matrix[0][0]=inst.transform.matrix[1][1]=inst.transform.matrix[2][2]=1;
    inst.instanceCustomIndex=seed;inst.mask=0xff;inst.instanceShaderBindingTableRecordOffset=0;
    inst.flags=0;inst.accelerationStructureReference=Bits(tokens[20+index].data());
    g.geometryType=::VK_GEOMETRY_TYPE_INSTANCES_KHR;auto& x=g.geometry.instances;
    x.sType=::VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    x.arrayOfPointers=VK_FALSE;x.data=Address(&inst);
  }
}
void ReadGeometry(const G& g,Words& w) {
  w.insert(w.end(),{Bits(g.sType),g.pNext!=nullptr,Bits(g.geometryType),Bits(g.flags)});
  switch(g.geometryType) {
    case ::VK_GEOMETRY_TYPE_TRIANGLES_KHR:{
      const auto& x=g.geometry.triangles;
      w.insert(w.end(),{Bits(x.sType),x.pNext!=nullptr,Bits(x.vertexFormat),AddressWord(x.vertexData),x.vertexStride,x.maxVertex,
                         Bits(x.indexType),AddressWord(x.indexData),AddressWord(x.transformData)});break;
    }
    case ::VK_GEOMETRY_TYPE_AABBS_KHR:{
      const auto& x=g.geometry.aabbs;
      w.insert(w.end(),{Bits(x.sType),x.pNext!=nullptr,AddressWord(x.data),x.stride});break;
    }
    case ::VK_GEOMETRY_TYPE_INSTANCES_KHR:{
      const auto& x=g.geometry.instances;
      w.insert(w.end(),{Bits(x.sType),x.pNext!=nullptr,Bits(x.arrayOfPointers),AddressWord(x.data)});break;
    }
    default:break; // never read an inactive or unrecognized public arm
  }
}
void ReadBuild(const I& x,Words& w) {
  w.insert(w.end(),{Bits(x.sType),x.pNext!=nullptr,Bits(x.type),Bits(x.flags),Bits(x.mode),
    Bits(x.srcAccelerationStructure),Bits(x.dstAccelerationStructure),x.geometryCount,x.pGeometries!=nullptr,
    x.ppGeometries!=nullptr,AddressWord(x.scratchData)});
  if(x.geometryCount>3)return;
  for(unsigned j=0;j<x.geometryCount;++j) {
    if(x.pGeometries)ReadGeometry(x.pGeometries[j],w);
    if(x.ppGeometries){w.push_back(x.ppGeometries[j]!=nullptr);if(x.ppGeometries[j])ReadGeometry(*x.ppGeometries[j],w);}
  }
}
void ReadRange(const R& r,Words& w){w.insert(w.end(),{r.primitiveCount,r.primitiveOffset,r.firstVertex,r.transformOffset});}
void ReadInfos(uint32_t n,const I* infos,Words& w) {
  w.insert(w.end(),{n,infos!=nullptr});if(infos&&n<=3)for(unsigned j=0;j<n;++j)ReadBuild(infos[j],w);
}
void ReadRanges(uint32_t n,const I* infos,const R* const* ranges,Words& w) {
  w.push_back(ranges!=nullptr);
  if(infos&&ranges&&n<=3)for(unsigned i=0;i<n;++i){
    w.push_back(ranges[i]!=nullptr);
    if(ranges[i]&&infos[i].geometryCount<=3)for(unsigned j=0;j<infos[i].geometryCount;++j)ReadRange(ranges[i][j],w);
  }
}
void ReadIndirect(uint32_t n,const I* infos,const ::VkDeviceAddress* addresses,const uint32_t* strides,
                  const uint32_t* const* counts,Words& w) {
  w.insert(w.end(),{addresses!=nullptr,strides!=nullptr,counts!=nullptr});
  if(n>3||!infos)return;
  for(unsigned i=0;i<n;++i) {
    if(addresses)w.push_back(addresses[i]);if(strides)w.push_back(strides[i]);
    if(counts){w.push_back(counts[i]!=nullptr);if(counts[i]&&infos[i].geometryCount<=3)
      for(unsigned j=0;j<infos[i].geometryCount;++j)w.push_back(counts[i][j]);}
  }
}
struct Data {
  Storage<I> infos{};
  std::array<Storage<G>,3> geometry{};
  std::array<Storage<const G*>,3> geometry_ptr{};
  std::array<Storage<R>,3> ranges{};
  Storage<const R*> range_ptr{};
  std::array<Storage<uint32_t>,3> primitives{};
  Storage<const uint32_t*> primitive_ptr{};
  Storage<::VkDeviceAddress> indirect{};
  Storage<uint32_t> strides{};
  void Init() {
    for(unsigned i=0;i<3;++i) {
      auto& info=infos.data[i];info.sType=::VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
      info.type=variant==2?::VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR : ::VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
      info.flags=seed?::VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR : ::VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
      info.mode=::VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
      info.dstAccelerationStructure=Token<::VkAccelerationStructureKHR>(6+i+seed*3);
      info.geometryCount=GeometryCount();info.scratchData=Writable(tokens[12+i].data());
      for(unsigned j=0;j<3;++j) {
        FillGeometry(geometry[i].data[j],3*i+j);
        geometry_ptr[i].data[j]=&geometry[i].data[j];
        ranges[i].data[j]={1,0,0,0};primitives[i].data[j]=1;
      }
      if(variant==1)info.ppGeometries=geometry_ptr[i].data.data();
      else info.pGeometries=geometry[i].data.data();
      range_ptr.data[i]=ranges[i].data.data();primitive_ptr.data[i]=primitives[i].data.data();
      indirect.data[i]=Bits(tokens[16+i].data());strides.data[i]=sizeof(R);
    }
  }
  Words After()const {
    Words w;infos.Guard(w);range_ptr.Guard(w);primitive_ptr.Guard(w);indirect.Guard(w);strides.Guard(w);
    for(unsigned i=0;i<3;++i){
      ReadBuild(infos.data[i],w);geometry[i].Guard(w);geometry_ptr[i].Guard(w);ranges[i].Guard(w);primitives[i].Guard(w);
      for(const auto& g:geometry[i].data)ReadGeometry(g,w);
      for(const auto& r:ranges[i].data)ReadRange(r,w);
      for(auto x:primitives[i].data)w.push_back(x);
      w.insert(w.end(),{indirect.data[i],strides.data[i]});
    }
    return w;
  }
};
::VkResult FakeHost(::VkDevice device,::VkDeferredOperationKHR deferred,uint32_t n,const I* infos,const R* const* ranges) {
  ++calls;host={calls,Bits(device),Bits(deferred)};ReadInfos(n,infos,host);ReadRanges(n,infos,ranges,host);return ::VK_SUCCESS;
}
void FakeCommand(::VkCommandBuffer command,uint32_t n,const I* infos,const R* const* ranges) {
  ++calls;host={calls,Bits(command)};ReadInfos(n,infos,host);ReadRanges(n,infos,ranges,host);
}
void FakeIndirect(::VkCommandBuffer command,uint32_t n,const I* infos,const ::VkDeviceAddress* addresses,const uint32_t* strides,const uint32_t* const* counts) {
  ++calls;host={calls,Bits(command)};ReadInfos(n,infos,host);ReadIndirect(n,infos,addresses,strides,counts,host);
}
::VkAccelerationStructureBuildTypeKHR BuildType(){return device_address?::VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR : ::VK_ACCELERATION_STRUCTURE_BUILD_TYPE_HOST_KHR;}
void FillSizes(S& out){out.sType=::VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
  out.accelerationStructureSize=0x100000000ULL+seed*16+variant;
  out.updateScratchSize=0x200000000ULL+seed*32+variant;
  out.buildScratchSize=0x300000000ULL+seed*64+variant;}
void FakeSizes(::VkDevice d,::VkAccelerationStructureBuildTypeKHR type,const I* info,const uint32_t* counts,S* out) {
  ++calls;host={calls,Bits(d),Bits(type),info!=nullptr,counts!=nullptr,out!=nullptr};
  if(info){ReadBuild(*info,host);if(counts&&info->geometryCount<=3)for(unsigned j=0;j<info->geometryCount;++j)host.push_back(counts[j]);}
  if(out){host.insert(host.end(),{Bits(out->sType),out->pNext!=nullptr});FillSizes(*out);}
}
void Check(unsigned op,const char* key,const char* name) {
  InitBerberis();operation=op;
  for(seed=0;seed<2;++seed)for(variant=0;variant<3;++variant){
    calls=0;host.clear();device_address=op==1||op==2||(op==3&&seed!=0);
    Data expected,guest;expected.Init();guest.Init();
    Block<S> size{},size_expected{};size.data[0].sType=::VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
    size_expected.data[0].sType=size.data[0].sType;FillSizes(size_expected.data[0]);
    uintptr_t target=op==0?Bits(&FakeHost):op==1?Bits(&FakeCommand):op==2?Bits(&FakeIndirect):Bits(&FakeSizes);
    auto handle=Bits(Device());auto lookup=Lookup(name,target,Route::Device,handle,false);
    Frame frame;Words want{1};
    if(op==3){
      frame.Put(Device());frame.Put(BuildType());frame.Put(&guest.infos.data[0]);frame.Put(guest.primitives[0].data.data());frame.Put(&size.data[0]);
      want.insert(want.end(),{handle,Bits(BuildType()),1,1,1});ReadBuild(expected.infos.data[0],want);
      for(unsigned j=0;j<GeometryCount();++j)want.push_back(expected.primitives[0].data[j]);
      want.insert(want.end(),{Bits(size.data[0].sType),0});
    }else{
      if(op==0){frame.Put(Device());frame.Put(static_cast<::VkDeferredOperationKHR>(nullptr));want.insert(want.end(),{handle,0});}
      else{frame.Put(Command());want.push_back(Bits(Command()));}
      frame.Put(InfoCount());frame.Put(guest.infos.data.data());ReadInfos(InfoCount(),expected.infos.data.data(),want);
      if(op==2){
        frame.Put(guest.indirect.data.data());frame.Put(guest.strides.data.data());frame.Put(guest.primitive_ptr.data.data());
        ReadIndirect(InfoCount(),expected.infos.data.data(),expected.indirect.data.data(),expected.strides.data.data(),expected.primitive_ptr.data.data(),want);
      }else{
        frame.Put(guest.range_ptr.data.data());ReadRanges(InfoCount(),expected.infos.data.data(),expected.range_ptr.data.data(),want);
      }
    }
    bool entered=lookup.pc==target&&frame.Invoke(lookup.pc);
    Words e{1,1,handle,target,1};Append(e,Frame::ExpectedEntry());e.push_back(0);e.push_back(want.size());Append(e,want);Append(e,expected.After());
    Words a{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,entered};Append(a,frame.entry);a.push_back(op==0?frame.Result<::VkResult>():0);a.push_back(host.size());Append(a,host);Append(a,guest.After());
    if(op==3){
      const auto& x=size_expected.data[0];const auto& y=size.data[0];
      e.insert(e.end(),{Bits(x.sType),x.pNext!=nullptr,x.accelerationStructureSize,x.updateScratchSize,x.buildScratchSize});
      a.insert(a.end(),{Bits(y.sType),y.pNext!=nullptr,y.accelerationStructureSize,y.updateScratchSize,y.buildScratchSize});
      size_expected.Guard(e);size.Guard(a);
    }
    Receipt(key,3*seed+variant,e,a);
  }
}
}
TEST(DISABLED_DigitalisC10vka,host_build){Check(0,"proc:vulkan:vkBuildAccelerationStructuresKHR","vkBuildAccelerationStructuresKHR");}
TEST(DISABLED_DigitalisC10vka,command_build){Check(1,"proc:vulkan:vkCmdBuildAccelerationStructuresKHR","vkCmdBuildAccelerationStructuresKHR");}
TEST(DISABLED_DigitalisC10vka,indirect_build){Check(2,"proc:vulkan:vkCmdBuildAccelerationStructuresIndirectKHR","vkCmdBuildAccelerationStructuresIndirectKHR");}
TEST(DISABLED_DigitalisC10vka,build_sizes){Check(3,"proc:vulkan:vkGetAccelerationStructureBuildSizesKHR","vkGetAccelerationStructureBuildSizesKHR");}
} // namespace berberis::c10
