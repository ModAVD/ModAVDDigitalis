#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Additional ordinary Vulkan ABI fixtures for owned nested input arrays,
strings, and allocator callback structures. Generated and executed only in CI.

Input pointer shapes come from the pinned public registry. Mutable nested
outputs, discriminated/opaque data, and unrecognized structures require
separate typed fixtures; this generator does not invent their lengths.
"""
import collections
import json
from pathlib import Path
import re

HERE=Path(__file__).resolve().parent
META=json.loads((HERE/"c10-complex.json").read_text())
SPECIAL=json.loads((HERE/"c10-special.json").read_text())
MORE=json.loads((HERE/"c10-more.json").read_text())
KNOWN=json.loads((HERE/"c10-known-chains.json").read_text())
CHAINS=KNOWN["chains"]
ROWS=META["commands"]+SPECIAL["commands"]+MORE["commands"]
TYPES={**META["types"],**SPECIAL["types"],**MORE["types"],**KNOWN["types"]}
GROUPS=tuple(f"vx{i}" for i in range(6))
NAME=re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
COUNT_TYPES={"uint32_t","uint64_t","size_t","VkDeviceSize"}
NESTED_NEG="forward:libvulkan:vkWaitSemaphores"


def public(t):
    if not NAME.fullmatch(t):raise ValueError(f"Bad public type: {t}")
    return "::"+t if t.startswith("Vk") else t


def members(t):
    return TYPES.get(t,{}).get("members")


def domain(t):
    vals=TYPES.get(t,{}).get("domain",[])
    if not all(re.fullmatch(r"-?\d+",v) for v in vals):raise ValueError(t)
    return "{"+",".join(f"{int(v)&((1<<64)-1)}ULL" for v in vals)+"}"


def kind(a):
    if a.get("special")=="opaquevalue":return "opaquevalue"
    if a["depth"]==0:return "value"
    if a["base"]=="VkAllocationCallbacks":return "allocator"
    if a["depth"]==2 and a["base"]=="void":return "ptrvalue"
    if a["depth"]==2 and a["base"]=="char":return "texts"
    if a["base"]=="char" and a.get("len")=="null-terminated":return "text"
    if a["base"]=="void":return "bytes"
    return "pointed"


def typename(a):
    return {"bytes":"uint8_t","text":"char","texts":"const char*",
            "ptrvalue":"void*","opaquevalue":"const void*"} .get(kind(a),public(a["base"]))


def parameter(a):
    if kind(a)=="texts":return "const char* const*"
    return ("const " if a["constant"] and a["depth"] else "")+public(a["type"])+("*"*a["depth"])


def linked(a):
    value=a.get("len")
    if value in (None,"null-terminated"):return None
    return value.split(",")[0]


def optional(a):
    return str(a.get("optional","")).split(",")[0]=="true"


def groups_for(fields):
    result=collections.defaultdict(list)
    for i,a in enumerate(fields):
        ref=linked(a)
        if ref:result[ref].append(i)
    return result


def scalar_fill(t,expr,p,slot,small=False):
    if members(t):return f"CFields<{public(t)}>::Fill({expr},{p},{slot});"
    return f"Scalar({expr},{p}.values,{slot},{domain(t)},{str(small).lower()});"


def read(t,expr,w):
    if members(t):return f"CFields<{public(t)}>::Read({expr},{w});"
    return f"{w}.push_back(Bits({expr}));"


def extent_member(a):
    ref=linked(a)
    return f"Extent(x.{ref})" if ref else "1u"


def validate():
    all_keys=[r["key"] for r in ROWS]
    if len(all_keys)!=len(set(all_keys)):raise ValueError("Duplicate extra C10 key")
    for r in ROWS:
        if not NAME.fullmatch(r["name"]) or r["name"]!=r["key"].rsplit(":",1)[1]:
            raise ValueError(f"Bad C10 key: {r['key']}")
        if r["route"] not in ("direct","device","instance") or not 0<=r["group"]<len(GROUPS):
            raise ValueError(f"Bad C10 route: {r['key']}")
        by_name={a["name"]:a for a in r["args"]}
        if len(by_name)!=len(r["args"]):raise ValueError(r["key"])
        for a in r["args"]:
            if a["array"] or a["depth"] not in (0,1,2):raise ValueError(f"Unsupported top-level parameter: {a}")
            if kind(a) in ("bytes","texts") and not linked(a):raise ValueError(f"Unbounded typed buffer: {a}")
            if kind(a)=="allocator" and (a["depth"]!=1 or not a["constant"]):raise ValueError(a)
            if a["depth"]==2 and kind(a) not in ("ptrvalue","texts"):raise ValueError(a)
            ref=linked(a)
            if ref:
                parts=ref.split("->")
                if len(parts)==1:
                    n=by_name.get(parts[0])
                elif len(parts)==2 and parts[0] in by_name:
                    n=next((m for m in members(by_name[parts[0]]["base"]) or [] if m["name"]==parts[1]),None)
                else:n=None
                if not n or n["base"] not in COUNT_TYPES or n["depth"]>1:
                    raise ValueError(f"Unknown public extent: {r['key']} {ref}")
    for t,meta in TYPES.items():
        fields=meta.get("members",[])
        by_name={m["name"]:m for m in fields}
        if len(by_name)!=len(fields):raise ValueError(f"Duplicate public member: {t}")
        for m in fields:
            if m["name"]=="pNext" or meta.get("special") or m.get("special"):continue
            if m["depth"] and (not m["constant"] or (m["depth"]==2 and kind(m)!="texts")):
                raise ValueError(f"Mutable or unrecognized nested pointer: {t}.{m['name']}")
            ref=linked(m)
            if ref and (ref not in by_name or by_name[ref]["depth"] or
                        by_name[ref]["base"] not in COUNT_TYPES):
                raise ValueError(f"Unknown public nested count: {t}.{m['name']} {ref}")
    return set(all_keys)


def structs():
    out=['#pragma once','#include "digitalis_ci_c10_complex_common.h"',
         '#include "digitalis_ci_c10_special_fields.h"',
         'namespace berberis::c10::complex {']
    done=set()
    def emit(t):
        ms=members(t)
        if t in done or not ms:return
        done.add(t)
        if TYPES[t].get("special"):return
        for m in ms:
            if m["name"] not in ("pNext","sType") and m.get("special")!="nullopaque":emit(m["base"])
        for node in CHAINS.get(t,[]):emit(node)
        typ=public(t)
        groups=groups_for([m for m in ms if m["name"]!="pNext"])
        out.extend([f"template<> struct CFields<{typ}> {{",
                    f"static void Fill({typ}& x,Context p,unsigned& slot) {{",
                    "(void)x;(void)p;(void)slot;"])
        # Populate public scalar counts and fixed/by-value fields before
        # attaching their dependent, bounded, owned pointer objects.
        for m in ms:
            n=m["name"];field=f"x.{n}"
            if n=="pNext":continue
            if m.get("stype"):
                if not NAME.fullmatch(m["stype"]):raise ValueError(f"Bad public sType {t}")
                out.append(f"{field}=::{m['stype']};")
            elif m["depth"]:continue
            elif m.get("special")=="shaderbytes":out.append(f"{field}=sizeof(kShaderWords);")
            elif m.get("special")=="representation_size":out.append(f"if(!p.values.output){field}=p.values.seed?8u:0u;")
            elif t=="VkPipelineExecutableInternalRepresentationKHR" and n=="isText":out.append(f"{field}=0;")
            elif t=="VkRayTracingShaderGroupCreateInfoKHR" and n=="type":out.append(f"{field}=::VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;")
            elif t=="VkRayTracingShaderGroupCreateInfoKHR" and n=="generalShader":out.append(f"{field}=0;")
            elif t=="VkRayTracingShaderGroupCreateInfoKHR" and n in ("closestHitShader","anyHitShader","intersectionShader"):out.append(f"{field}=VK_SHADER_UNUSED_KHR;")
            elif t=="VkMicromapUsageEXT" and n=="format":out.append(f"{field}=p.values.seed?2u:1u;")
            elif t=="VkMicromapBuildInfoEXT" and n=="usageCountsCount":out.append(f"{field}=p.variation==0?0u:p.variation==1?1u:3u;")
            elif t=="VkPipelineMultisampleStateCreateInfo" and n=="rasterizationSamples":
                out.append(f"{field}=p.variation==2?::VK_SAMPLE_COUNT_64_BIT : ::VK_SAMPLE_COUNT_1_BIT;")
            elif n in groups:
                nested_out=any(linked(q)==n and q.get("special")=="nestedoutput" for q in ms)
                if nested_out:out.append(f"if(!p.values.output){field}=Count(p.variation,true,slot++);else ++slot;")
                else:out.append(f"{field}=Count(p.variation,{str(optional(m)).lower()},slot++);")
            elif m["array"]:
                out.append(f"Each({field},[&](auto& e){{{scalar_fill(m['base'],'e','p','slot')}}});")
                if m["base"]=="char":out.append(f"{field}[std::size({field})-1]=0;")
            else:
                small=any(k in n.lower() for k in ("count","index","level","layer"))
                out.append(scalar_fill(m["base"],field,"p","slot",small))
        if t=="VkConvertCooperativeVectorMatrixInfoNV":
            out.extend(["x.srcSize=16;x.numRows=2;x.numColumns=2;x.srcStride=8;x.dstStride=8;",
                        "x.srcComponentType=::VK_COMPONENT_TYPE_FLOAT32_KHR;x.dstComponentType=::VK_COMPONENT_TYPE_FLOAT32_KHR;",
                        "x.srcLayout=::VK_COOPERATIVE_VECTOR_MATRIX_LAYOUT_ROW_MAJOR_NV;x.dstLayout=::VK_COOPERATIVE_VECTOR_MATRIX_LAYOUT_ROW_MAJOR_NV;",
                        "if(!address_device&&!p.values.seed)x.dstData.hostAddress=nullptr;"])
        if t in ("VkImageToMemoryCopy","VkMemoryToImageCopy"):
            out.extend(["x.memoryRowLength=0;x.memoryImageHeight=0;",
                        "x.imageSubresource={::VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};",
                        "x.imageOffset={0,0,0};x.imageExtent={1+p.values.seed,2,1};"])
        if t=="VkCopyImageToMemoryInfo":out.append("x.srcImageLayout=::VK_IMAGE_LAYOUT_GENERAL;x.flags=0;")
        if t=="VkCopyMemoryToImageInfo":out.append("x.dstImageLayout=::VK_IMAGE_LAYOUT_GENERAL;x.flags=0;")
        for m in ms:
            n=m["name"];field=f"x.{n}"
            if n=="pNext" or not m["depth"]:continue
            k=kind(m);length=extent_member(m);special=m.get("special")
            if special=="shaderwords":out.append(f"{field}=OwnedShader(p);")
            elif special=="version32":out.append(f"{field}=VersionData(p,slot);")
            elif special=="samplemask":out.append(f"{field}=SampleMask(p,x.rasterizationSamples,slot);")
            elif special=="returnedtext":out.append(f"{field}=ReturnedText(p);")
            elif special=="ownedopaque":out.append(f"Scalar({field},p.values,slot);")
            elif special=="presentresults":out.append(f"{field}=OwnedArray<::VkResult>(p,{length},slot,[](auto& e,unsigned&){{e=::VK_SUCCESS;}});")
            elif special=="nullopaque":out.append(f"{field}=nullptr;")
            elif special=="usage_direct":out.append(f"{field}=p.variation==2?nullptr:OwnedArray<::VkMicromapUsageEXT>(p,{length},slot,[&](auto& e,unsigned& cursor){{{scalar_fill(m['base'],'e','p','cursor')}}});")
            elif special=="usage_indirect":out.append(f"{field}=p.variation!=2?nullptr:OwnedPointerArray<::VkMicromapUsageEXT>(p,{length},slot,[&](auto& e,unsigned& cursor){{{scalar_fill(m['base'],'e','p','cursor')}}});")
            elif special=="nestedoutput":
                ref=linked(m);base=public(m["base"])
                out.append(f"if(!p.values.output){field}=OwnedArray<{base}>(p,{length},slot,[&](auto& e,unsigned& cursor){{{scalar_fill(m['base'],'e','p','cursor')}}});")
                out.append(f"else if({field}&&{length}<=3)for(unsigned j=0;j<{length};++j){{{scalar_fill(m['base'],field+'[j]','p','slot')}}}else if(!{field}&&x.{ref}==0)x.{ref}=2;")
            elif special=="matrix_size":out.append(f"{field}=OwnedArray<size_t>(p,1,slot,[&](auto& e,unsigned&){{e=address_device||p.values.seed?16u:0u;}});")
            elif special=="representation":out.append(f"if(!p.values.output){field}=RepresentationData(p,slot);else WriteRepresentation(x,p);")
            elif special in ("pixels_input","pixels_output"):out.append(f"{field}=OwnedPixels(p,slot);")
            elif k=="text":out.append(f"{field}=OwnedText(p,slot);")
            elif k=="texts":out.append(f"{field}=OwnedTextArray(p,{length},slot);")
            else:
                base="uint8_t" if k=="bytes" else m["base"]
                out.append(f"{field}=OwnedArray<{public(base)}>(p,{length},slot,[&](auto& e,unsigned& cursor){{{scalar_fill(base,'e','p','cursor')}}});")
        if t in CHAINS:
            out.append("if(!p.values.output&&p.arena){x.pNext=nullptr;")
            for i,node in enumerate(CHAINS[t]):
                out.append(f"if(p.variation>{i}){{auto* node{i}=p.arena->Make<{public(node)},1>();")
                out.append(f"CFields<{public(node)}>::Fill(*node{i},p,slot);node{i}->pNext=nullptr;")
                prev="x.pNext" if i==0 else f"node{i-1}->pNext"
                out.append(f"{prev}=node{i};")
            out.extend("}" for _ in CHAINS[t])
            out.append("}")
        out.extend(["}",f"static void Read(const {typ}& x,Words& w) {{","(void)x;(void)w;"])
        for m in ms:
            n=m["name"];field=f"x.{n}"
            if n=="pNext":out.append("w.push_back(x.pNext!=nullptr);")
            elif not m["depth"]:
                if m["array"]:out.append(f"Each({field},[&](const auto& e){{{read(m['base'],'e','w')}}});")
                else:out.append(read(m["base"],field,"w"))
            else:
                k=kind(m);length=extent_member(m);special=m.get("special")
                if special=="shaderwords":out.append(f"ReadShader({field},x.codeSize,w);")
                elif special=="version32":out.append(f"ReadVersion({field},w);")
                elif special=="samplemask":out.append(f"ReadArray({field},MaskWords(x.rasterizationSamples),w,[](auto e,Words& dst){{dst.push_back(Bits(e));}});")
                elif special=="ownedopaque":out.append(f"w.push_back(Bits({field}));")
                elif special=="returnedtext":out.append(f"w.push_back(Bits({field}));ReadText({field},w);")
                elif special=="nullopaque":out.append(f"w.push_back({field}!=nullptr);")
                elif special=="usage_indirect":out.append(f"ReadPointerArray({field},{length},w,[](const auto& e,Words& d){{{read(m['base'],'e','d')}}});")
                elif special=="representation":out.append("ReadRepresentation(x,w);")
                elif special in ("pixels_input","pixels_output"):out.append(f"ReadPixels({field},x.imageExtent,w,true);")
                elif k=="text":out.append(f"ReadText({field},w);")
                elif k=="texts":out.append(f"ReadTextArray({field},{length},w);")
                else:
                    base="uint8_t" if k=="bytes" else m["base"]
                    ptr=f"static_cast<const uint8_t*>({field})" if k=="bytes" else field
                    out.append(f"ReadArray({ptr},{length},w,[&](const auto& e,Words& dst){{{read(base,'e','dst')}}});")
        if t in CHAINS:
            out.append("const void* next=x.pNext;")
            for node in CHAINS[t]:
                stype=next(m["stype"] for m in members(node) if m.get("stype"))
                out.append("w.push_back(next!=nullptr);")
                out.append("if(!next)return;")
                out.append(f"const bool {node}_known=ReadNode<{public(node)}>(next,::{stype});w.push_back({node}_known);if(!{node}_known)return;")
                out.append(f"const auto& typed=*static_cast<const {public(node)}*>(next);".replace("typed",node+"_typed"))
                out.append(f"CFields<{public(node)}>::Read({node}_typed,w);next={node}_typed.pNext;")
            out.append("w.push_back(next==nullptr);")
        out.append("}")
        if t=="VkPresentInfoKHR":
            out.extend([f"static void ReadInput(const {typ}& x,Words& w) {{",
                        "w.insert(w.end(),{Bits(x.sType),x.pNext!=nullptr,Bits(x.waitSemaphoreCount)});",
                        "ReadArray(x.pWaitSemaphores,Extent(x.waitSemaphoreCount),w,[](auto e,Words& d){d.push_back(Bits(e));});",
                        "w.push_back(Bits(x.swapchainCount));",
                        "ReadArray(x.pSwapchains,Extent(x.swapchainCount),w,[](auto e,Words& d){d.push_back(Bits(e));});",
                        "ReadArray(x.pImageIndices,Extent(x.swapchainCount),w,[](auto e,Words& d){d.push_back(Bits(e));});",
                        "w.insert(w.end(),{x.pResults!=nullptr,Extent(x.swapchainCount)});", "}"])
        if t=="VkImageToMemoryCopy":
            out.extend([f"static void ReadInput(const {typ}& x,Words& w) {{",
                        "w.insert(w.end(),{Bits(x.sType),x.pNext!=nullptr});ReadPixels(x.pHostPointer,x.imageExtent,w,false);",
                        "w.insert(w.end(),{x.memoryRowLength,x.memoryImageHeight});",
                        "CFields<::VkImageSubresourceLayers>::Read(x.imageSubresource,w);",
                        "CFields<::VkOffset3D>::Read(x.imageOffset,w);CFields<::VkExtent3D>::Read(x.imageExtent,w);", "}"])
        if t=="VkCopyImageToMemoryInfo":
            out.extend([f"static void ReadInput(const {typ}& x,Words& w) {{",
                        "w.insert(w.end(),{Bits(x.sType),x.pNext!=nullptr,Bits(x.flags),Bits(x.srcImage),Bits(x.srcImageLayout),x.regionCount});",
                        "ReadArray(x.pRegions,Extent(x.regionCount),w,[](const auto& e,Words& d){CFields<::VkImageToMemoryCopy>::ReadInput(e,d);});", "}"])
        out.extend([f"static void Header(const {typ}& x,Words& w) {{","(void)x;(void)w;"])
        for m in ms:
            if m["name"]=="pNext":out.append("w.push_back(x.pNext!=nullptr);")
            elif m.get("stype"):out.append("w.push_back(Bits(x.sType));")
            elif m.get("special")=="nestedoutput":out.append(f"w.insert(w.end(),{{Bits(x.{linked(m)}),x.{m['name']}!=nullptr}});")
            elif m.get("special")=="representation":out.append("w.insert(w.end(),{Bits(x.dataSize),x.pData!=nullptr});")
        out.extend(["}","};"])
    for t in sorted(TYPES):emit(t)
    return "\n".join(out+["}",""])


def has_count(t,seen=None):
    seen=set() if seen is None else seen
    if t in seen:return False
    seen.add(t)
    return any(linked(m) or (m["name"] not in ("pNext","sType") and has_count(m["base"],seen))
               for m in members(t) or [])


def variant_count(t,seen=None):
    seen=set() if seen is None else seen
    if t in seen:return 1
    seen.add(t)
    special=TYPES.get(t,{}).get("special")
    result=max(3 if t in CHAINS else 1,{"clearvalue":4,"clearcolor":3,"performance":5,"statistic":4}.get(special,1))
    for m in members(t) or []:
        if m.get("special")=="samplemask":result=max(result,3)
        if m["name"] not in ("pNext","sType"):result=max(result,variant_count(m["base"],seen))
    return result

def variants(r):
    base=3 if any(linked(a) or has_count(a["base"]) for a in r["args"]) else 1
    return max(base,*(variant_count(a["base"]) for a in r["args"]))


def rows_for(group):
    return [r for r in ROWS if GROUPS[r["group"]]==group]


def specs(group):
    return {r["key"]:{"test":f"DISABLED_DigitalisC10{group}.x{ROWS.index(r)}","vectors":2*variants(r)}
            for r in rows_for(group)}


def negatives(group):
    r=next(r for r in ROWS if r["key"]==NESTED_NEG)
    if GROUPS[r["group"]]!=group:return {}
    return {"negative:c10_nested_value":{"test":f"DISABLED_DigitalisC10{group}.negative_nested_value",
            "vectors":2*variants(r),"fault":"nested-value"}}


def count_member(row,ref,host=False,obj=""):
    parts=ref.split("->")
    i=next(i for i,a in enumerate(row["args"]) if a["name"]==parts[0])
    a=row["args"][i]
    if len(parts)==2:
        if not a["depth"]:raise ValueError(ref)
        return f"(h{i}?h{i}->{parts[1]}:4u)" if host else f"{obj}a{i}.data[0].{parts[1]}"
    if a["depth"]:return f"(h{i}?*h{i}:4u)" if host else f"{obj}a{i}.data[0]"
    return f"h{i}" if host else f"{obj}a{i}"


def top_count(row,i,host=False,obj=""):
    ref=linked(row["args"][i])
    return f"Extent({count_member(row,ref,host,obj)})" if ref else "1u"


def route(row):
    if row["route"]=="direct":return "Global"
    if row["route"]=="device":return "Device"
    if row["args"] and row["args"][0]["type"] in ("VkInstance","VkPhysicalDevice"):return "Instance"
    return "Global"


def fill_storage(a,expr,p,slot):
    k=kind(a)
    if k in ("ptrvalue","opaquevalue"):return f"Scalar({expr},{p}.values,{slot});"
    return scalar_fill("uint8_t" if k=="bytes" else a["base"],expr,p,slot)


def read_storage(a,expr,w):
    k=kind(a)
    if k in ("ptrvalue","opaquevalue"):return f"{w}.push_back(Bits({expr}));"
    return read("uint8_t" if k=="bytes" else a["base"],expr,w)


def hostptr(a,i,output=False):
    if kind(a)=="bytes":
        return f"static_cast<{' ' if output else 'const '}uint8_t*>(h{i})"
    return f"h{i}"


def header_type(a):
    return typename(a)


def emit_case(row,group,key,test,negative=False):
    args=row["args"];nvar=variants(row);grp=groups_for(args)
    ident=ROWS.index(row);ns=f"extra_{ident}"+("_negative" if negative else "")
    result=public(row["result"])
    sig=", ".join(f"{parameter(a)} h{i}" for i,a in enumerate(args))
    o=[f"namespace {ns} {{","unsigned seed,variation,calls;","Words host;"]
    if row["allocator"]:o.append("AllocatorFixture allocator;")
    o+=["struct Data {","Arena arena;"]
    for i,a in enumerate(args):
        k=kind(a);t=typename(a)
        o.append(f"{'Storage<'+t+(',16' if k=='text' else '')+'>' if a['depth'] and k!='opaquevalue' else t} a{i}{{}};")
    o+=["void Init(){","Context p{Pattern{seed,0},variation,&arena};","(void)p;"]
    for i,a in enumerate(args):
        k=kind(a);o.append(f"{{unsigned slot={1+400*i};(void)slot;")
        if k=="allocator":o.append(f"a{i}.data[0]=allocator.value;")
        elif k=="text":o.append(f"Text(a{i}.data.data(),p,slot);")
        elif k=="texts":o.append(f"for(auto& x:a{i}.data)x=OwnedText(p,slot);")
        elif a["depth"] and k!="opaquevalue":o.append(f"for(auto& x:a{i}.data){{{fill_storage(a,'x','p','slot')}}}")
        else:o.append(fill_storage(a,f"a{i}","p","slot"))
        o.append("}")
        if row["name"]=="vkGetMicromapBuildSizesEXT" and a["name"]=="buildType":
            o.append(f"a{i}=::VK_ACCELERATION_STRUCTURE_BUILD_TYPE_HOST_KHR;")
    for ref,slots in grp.items():
        first=ref.split("->")[0]
        idx=next(i for i,a in enumerate(args) if a["name"]==first)
        count=args[idx]
        if "->" in ref:
            member=ref.split("->")[1]
            count=next(m for m in members(count["base"]) if m["name"]==member)
        zero=optional(count) if not count["depth"] else all(optional(args[i]) for i in slots)
        o.append(f"{count_member(row,ref)}=Count(variation,{str(zero).lower()},{idx});")
    o+=["}","Words Before()const{","Words w{1};"]
    count_args={ref for ref in grp if "->" not in ref}
    for i,a in enumerate(args):
        k=kind(a)
        if not a["depth"] or k=="opaquevalue":o.append(read_storage(a,f"a{i}","w"));continue
        if k=="allocator":o.append("allocator.Expected(w);");continue
        if k=="text":o.append(f"ReadText(a{i}.data.data(),w);");continue
        n=top_count(row,i)
        if k=="texts":o.append(f"ReadTextArray({n}?a{i}.data.data():nullptr,{n},w);");continue
        o.extend([f"{{const unsigned n={n};w.insert(w.end(),{{n!=0,n}});",
                  "for(unsigned j=0;j<n;++j){"])
        if a["base"] in ("VkPresentInfoKHR","VkCopyImageToMemoryInfo"):o.append(f"CFields<{public(a['base'])}>::ReadInput(a{i}.data[j],w);")
        elif a["constant"] or a["name"] in count_args:o.append(read_storage(a,f"a{i}.data[j]","w"))
        else:o.append(f"CFields<{header_type(a)}>::Header(a{i}.data[j],w);")
        o.extend(["}}"])
    o+=["return w;","}","void Output(){","Context p{Pattern{seed,1},variation,nullptr};","(void)p;"]
    for i,a in enumerate(args):
        if a["base"]=="VkConvertCooperativeVectorMatrixInfoNV" and row["name"]=="vkConvertCooperativeVectorMatrixNV":
            o.append(f"if(a{i}.data[0].pDstSize)*a{i}.data[0].pDstSize=16;");continue
        if a["base"]=="VkPresentInfoKHR":
            o.append(f"PresentResults(a{i}.data[0],seed);");continue
        if a["base"]=="VkCopyImageToMemoryInfo":
            o.append(f"WritePixels(a{i}.data[0],seed);");continue
        if not a["depth"] or a["constant"] or kind(a)=="opaquevalue" or a["name"] in count_args:continue
        n=top_count(row,i)
        o.append(f"{{unsigned slot={1+400*i};const unsigned n={n};for(unsigned j=0;j<n;++j){{{fill_storage(a,f'a{i}.data[j]','p','slot')}}}}}")
    for i,a in enumerate(args):
        if a["name"] in count_args and a["depth"] and not a["constant"]:
            o.append(f"if(a{i}.data[0]==0)a{i}.data[0]=2;")
    o+=["}","Words After()const{","Words w;"]
    for i,a in enumerate(args):
        k=kind(a)
        if not a["depth"] or k=="opaquevalue":o.append(read_storage(a,f"a{i}","w"));continue
        o.append(f"a{i}.Guard(w);")
        if k=="allocator":o.append(f"for(const auto& x:a{i}.data)AllocatorFixture::ReadGuest(x,w);")
        elif k=="text":o.append(f"for(auto c:a{i}.data)w.push_back(Bits(c));")
        elif k=="texts":o.append(f"for(const auto* x:a{i}.data)ReadText(x,w);")
        else:o.append(f"for(const auto& x:a{i}.data){{{read_storage(a,'x','w')}}}")
    o+=["arena.Guard(w);return w;","}","};",f"{result} Fake({sig}) {{",
        "++calls;host={calls};"]
    for i,a in enumerate(args):
        k=kind(a)
        if not a["depth"] or k=="opaquevalue":o.append(read_storage(a,f"h{i}","host"));continue
        if k=="allocator":o.append(f"allocator.Fire(h{i},host);");continue
        if k=="text":o.append(f"ReadText(h{i},host);");continue
        n=top_count(row,i,True)
        if k=="texts":o.append(f"ReadTextArray(h{i},{n},host);");continue
        ptr=hostptr(a,i)
        o.extend([f"{{const unsigned n={n};host.insert(host.end(),{{h{i}!=nullptr,n}});",
                  f"if(h{i}&&n<=3)for(unsigned j=0;j<n;++j){{"])
        if a["base"] in ("VkPresentInfoKHR","VkCopyImageToMemoryInfo"):o.append(f"CFields<{public(a['base'])}>::ReadInput({ptr}[j],host);")
        elif a["constant"] or a["name"] in count_args:o.append(read_storage(a,f"{ptr}[j]","host"))
        else:o.append(f"CFields<{header_type(a)}>::Header({ptr}[j],host);")
        o.extend(["}}"])
    o+=["Context p{Pattern{seed,1},variation,nullptr};","(void)p;"]
    for i,a in enumerate(args):
        if a["base"]=="VkConvertCooperativeVectorMatrixInfoNV" and row["name"]=="vkConvertCooperativeVectorMatrixNV":
            o.append(f"if(h{i}&&h{i}->pDstSize)*h{i}->pDstSize=16;");continue
        if a["base"]=="VkPresentInfoKHR":
            o.append(f"if(h{i})PresentResults(*h{i},seed);");continue
        if a["base"]=="VkCopyImageToMemoryInfo":
            o.append(f"if(h{i})WritePixels(*h{i},seed);");continue
        if not a["depth"] or a["constant"] or kind(a)=="opaquevalue" or a["name"] in count_args:continue
        ptr=hostptr(a,i,True);n=top_count(row,i,True)
        o.append(f"{{unsigned slot={1+400*i};const unsigned n={n};if(h{i}&&n<=3)for(unsigned j=0;j<n;++j){{{fill_storage(a,f'{ptr}[j]','p','slot')}}}}}")
    for i,a in enumerate(args):
        if a["name"] in count_args and a["depth"] and not a["constant"]:o.append(f"if(h{i}&&*h{i}==0)*h{i}=2;")
    o.extend([f"return Result<{result}>(p.values);","}",
              f"static_assert(std::is_same_v<decltype(&Fake),::PFN_{row['name']}>);",
              f"TEST_F(DISABLED_DigitalisC10{group},{test}){{","InitBerberis();"])
    if row["allocator"]:o.append("ASSERT_TRUE(allocator.Init());")
    o.extend([f"for(seed=0;seed<2;++seed)for(variation=0;variation<{nvar};++variation){{",
              f"active_variant=variation;address_device={str(row['name'].startswith('vkCmd')).lower()};host.clear();calls=0;"])
    if row["allocator"]:o.append("allocator.Seed(seed);")
    o+=["Data expected,guest;expected.Init();guest.Init();",
        "Words want=expected.Before();expected.Output();"]
    if negative:
        off=next(i for i,a in enumerate(args) if a["base"]=="VkSemaphoreWaitInfo")
        # A required, positive ordinary semaphore count carries an
        # independent local timeline value. Change that one live input.
        o.append(f"ASSERT_NE(guest.a{off}.data[0].pValues,nullptr);const_cast<uint64_t*>(guest.a{off}.data[0].pValues)[0]+=1;")
    o.append("Frame frame;")
    for i,a in enumerate(args):
        if a["depth"] and kind(a)!="opaquevalue":
            n=top_count(row,i,False,"guest.")
            o.append(f"frame.Put({n}?guest.a{i}.data.data():nullptr);")
        else:o.append(f"frame.Put(guest.a{i});")
    direct=row["route"]=="direct";rt=route(row);named=direct and row.get("extra",False)
    handle="0" if direct or rt=="Global" else "Bits(handles.at(16380).data())"
    o.extend([f"const auto target=Bits(&Fake);const uintptr_t handle={handle};",
              f'auto lookup=Lookup("{row["name"]}",target,Route::{rt},handle,{str(direct).lower()});',
              "const bool invoked=lookup.pc==target&&"+("InvokeNamed(frame,lookup.pc);" if named else "frame.Invoke(lookup.pc);"),
              f"Words e{{{0 if direct else 1},1,handle,target,1}};Append(e,{'ExpectedNamedEntry()' if named else 'Frame::ExpectedEntry()'});",
              f"e.push_back(ExpectedResult<{result}>(Pattern{{seed,1}}));e.push_back(want.size());Append(e,want);Append(e,expected.After());",
              "Words a{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,invoked};",
              f"Append(a,frame.entry);a.push_back(frame.Result<{result}>());a.push_back(host.size());Append(a,host);Append(a,guest.After());",
              f'Receipt("{key}",seed*{nvar}+variation,e,a);',
              "}","}",f"}}  // namespace {ns}"])
    return "\n".join(o)


def fixture_sources(bt,api,group,catalog):
    from dynamic_forwarding import source_prefix
    from custom_forwarding import insert
    table=(api/"libvulkan/proxy/trampolines_arm64_to_x86_64-inl.h").read_text()
    custom=json.loads((api/"libvulkan/proxy/custom_trampolines_arm64_to_x86_64.json").read_text())["symbols"]
    rows=rows_for(group)
    for r in rows:
        n=r["name"]
        if r["route"]=="direct":
            match=re.search(r'\{"'+re.escape(n)+r'"\s*,\s*([^,\n]+)',table)
            if not match or match[1].strip()!="DoCustomTrampolineWithThunk_"+n:
                raise ValueError(f"Actual ordinary direct Vulkan wrapper changed: {n}")
        elif "handwritten" not in catalog[r["key"]][0] and not r.get("extra"):
            chosen=custom.get(n,{}).get("call_method","ordinary/generated")
            if not catalog[r["key"]][0].endswith(";"+chosen):
                raise ValueError(f"Actual ordinary lookup Vulkan wrapper changed: {n}")
    vk=source_prefix((api/"libvulkan/proxy/vulkan_trampolines.cc").read_text(),"}  // namespace berberis")
    marker="std::mutex g_primary_command_buffer_mutex;"
    vk=insert(vk,marker,"[[maybe_unused]] "+marker)
    bridge=insert((HERE/"c9_vulkan_bridge.cc").read_text(),"// @UPSTREAM_VULKAN@",vk)
    named_rows=[r for r in rows if r["route"]=="direct" and r.get("extra")]
    if named_rows:
        extra=(bt/"android_api/digitalis_extra_proxy/digitalis_extra_libvulkan_trampolines.cc").read_text()
        for r in named_rows:
            if not re.search(r'\{"'+re.escape(r["name"])+r'"\s*,\s*DoTrampoline_'+re.escape(r["name"])+r'\s*,\s*nullptr\}',extra):
                raise ValueError(f"Actual ordinary extra row changed: {r['name']}")
        extra=insert(extra,'REGISTER_DIGITALIS_EXTRA_TRAMPOLINE_OVERRIDES("libvulkan.so", kDigitalisLibVulkanOverrides)',
                     "// Use the actual named wrapper in the ordinary local fixture.")
        bridge+="\n"+extra+"\n"
    bridge+='\n#include "digitalis_ci_c10_common.h"\nnamespace berberis::c10 {\n'
    bridge+='GuestAddr Direct(const char* name,uintptr_t target) {\n'
    for r in rows:
        if r["route"]=="direct":
            n=r["name"]
            if r.get("extra"):
                bridge+=(f'if(std::strcmp(name,"{n}")==0){{static ChainedTrampoline chain;'
                         f'chain={{DoCustomTrampolineWithThunk_{n},reinterpret_cast<void*>(target)}};'
                         f'MakeTrampolineCallable(static_cast<GuestAddr>(target),false,DoTrampoline_{n},&chain,name);'
                         f'return static_cast<GuestAddr>(target);}}\n')
            else:
                bridge+=(f'if(std::strcmp(name,"{n}")==0){{WrapHostFunctionImpl(reinterpret_cast<void*>(target),'
                         f'DoCustomTrampolineWithThunk_{n},name);return static_cast<GuestAddr>(target);}}\n')
    bridge+='(void)name;(void)target;return 0;\n}\n}\n'
    callbacks=insert((HERE/"remaining_callback_common.h").read_text(),"void OrdinaryReceipt(",
                     "[[maybe_unused]] void OrdinaryReceipt(")
    files={
        "digitalis_ci_c9_common.h":(HERE/"c9_common.h").read_text(),
        "digitalis_ci_c9_proc_common.h":(HERE/"c9_proc_common.h").read_text(),
        "digitalis_ci_c10_common.h":(HERE/"c10_common.h").read_text(),
        "digitalis_ci_remaining_callback_common.h":callbacks,
        "digitalis_ci_c10_complex_common.h":(HERE/"c10_complex_common.h").read_text(),
        "digitalis_ci_c10_special_fields.h":(HERE/"c10_special_fields.h").read_text(),
        "digitalis_ci_c10_complex_structs.h":structs(),
        "digitalis_ci_c10_complex_bridge.cc":bridge,
    }
    for i,start in enumerate(range(0,len(rows),8)):
        chunk=rows[start:start+8]
        src=['#include "digitalis_ci_c10_complex_structs.h"','namespace berberis::c10::complex {',
             f"class DISABLED_DigitalisC10{group}:public TranslationTest {{}};"]
        for r in chunk:src.append(emit_case(r,group,r["key"],"x"+str(ROWS.index(r))))
        if i==0 and negatives(group):
            r=next(r for r in rows if r["key"]==NESTED_NEG)
            src.append(emit_case(r,group,"negative:c10_nested_value","negative_nested_value",True))
        files[f"digitalis_ci_c10_complex_{i}.cc"]="\n".join(src+["}",""])
    return files
