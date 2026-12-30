//
// Copyright (C) 2024 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//

package main

import (
	"berberis/cpp_types"
	"berberis/vulkan_xml"
	"bytes"
	"strings"
	"testing"
)

func TestAreBaseTypesDeclared(t *testing.T) {
	foo_type := vulkan_xml.ExtendedStruct(cpp_types.StructType("Foo", []cpp_types.FieldInfo{
		cpp_types.Field("i", cpp_types.UInt32TType)}), false, "")
	bar_type := vulkan_xml.ExtendedStruct(cpp_types.StructType("Bar", []cpp_types.FieldInfo{
		cpp_types.Field("i", cpp_types.UInt32TType),
		cpp_types.Field("j", cpp_types.UInt64TType)}), false, "")
	declared_types := make(map[string]cpp_types.Type)
	if areBaseTypesDeclared(foo_type, declared_types) {
		t.Error("Directly referred type is not declared, but areBaseTypesDeclared reports it as declared")
	}
	if areBaseTypesDeclared(bar_type, declared_types) {
		t.Error("Directly referred type Bar is not declared, but areBaseTypesDeclared reports it as declared")
	}
	if areBaseTypesDeclared(cpp_types.ArrayType(foo_type, 1), declared_types) {
		t.Error("Directly referred array of type Foo is not declared, but areBaseTypesDeclared reports it as declared")
	}
	if areBaseTypesDeclared(cpp_types.ArrayType(bar_type, 1), declared_types) {
		t.Error("Directly referred array o type Bar is not declared, but areBaseTypesDeclared reports it as declared")
	}
	if areBaseTypesDeclared(cpp_types.PointerType(foo_type), declared_types) {
		t.Error("Pointer for non-opaque struct is not declared, but areBaseTypesDeclared reports it as declared")
	}
	if !areBaseTypesDeclared(cpp_types.PointerType(cpp_types.OpaqueType("struct Baz")), declared_types) {
		t.Error("Pointer for opaque struct must always be considered declared, but areBaseTypesDeclared reports it as not declared")
	}
	declared_types["struct Foo"] = foo_type
	declared_types["struct Bar"] = bar_type
	if !areBaseTypesDeclared(foo_type, declared_types) {
		t.Error("Directly referred defined types are declared, but areBaseTypesDeclared reports it as not declared")
	}
	if !areBaseTypesDeclared(bar_type, declared_types) {
		t.Error("Directly referred defined types are declared, but areBaseTypesDeclared reports it as not declared")
	}
	if !areBaseTypesDeclared(cpp_types.ArrayType(foo_type, 1), declared_types) {
		t.Error("Directly referred arrays of defined types are considred declared, but areBaseTypesDeclared reports them as not declared")
	}
	if !areBaseTypesDeclared(cpp_types.ArrayType(bar_type, 1), declared_types) {
		t.Error("Directly referred arrays of defined types are considred declared, but areBaseTypesDeclared reports them as not declared")
	}
	if !areBaseTypesDeclared(cpp_types.PointerType(bar_type), declared_types) {
		t.Error("Indirectly referred types are considered declared, but areBaseTypesDeclared reports them as not declared")
	}
}

func testStruct(name string, optional_value string, extra_fields ...cpp_types.FieldInfo) cpp_types.Type {
	fields := []cpp_types.FieldInfo{
		vulkan_xml.ExtendedField("sType", cpp_types.UInt32TType, nil, nil),
		vulkan_xml.ExtendedField("pNext", cpp_types.PointerType(cpp_types.VoidType), nil, nil)}
	fields = append(fields, extra_fields...)
	return vulkan_xml.ExtendedStruct(cpp_types.StructType(name, fields), optional_value != "", optional_value)
}

func TestUnknownOptionalStructures(t *testing.T) {
	callback_type := cpp_types.PointerType(cpp_types.FunctionType(cpp_types.VoidType, []cpp_types.FieldInfo{}))
	names := []string{"VkCallbackNode", "VkPlainNode"}
	types := map[string]cpp_types.Type{
		"VkCallbackNode": testStruct("VkCallbackNode", "VK_STRUCTURE_TYPE_CALLBACK_NODE",
			vulkan_xml.ExtendedField("pfnCallback", callback_type, nil, nil)),
		"VkPlainNode": testStruct("VkPlainNode", "VK_STRUCTURE_TYPE_PLAIN_NODE")}
	conversion := map[string]*NeededConvertor{
		"VkCallbackNode": &NeededConvertor{need_const_convertor: true},
		"VkPlainNode":    &NeededConvertor{}}
	var lp64 bytes.Buffer
	if err := printConvertOptionalStructures(&lp64, names, types, conversion, cpp_types.X86_64, cpp_types.Arm64); err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(lp64.String(), "      case BERBERIS_VK_STRUCTURE_TYPE_CALLBACK_NODE:\n        return false;\n      default:\n        continue;") {
		t.Error("Unknown structures must be passed on with LP64 ABIs, structures with function pointers must be converted")
	}
	if !strings.Contains(lp64.String(), "BERBERIS_VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO") {
		t.Error("Loader structures hold function pointers and must not be passed on")
	}
	var ilp32 bytes.Buffer
	if err := printConvertOptionalStructures(&ilp32, names, types, conversion, cpp_types.X86, cpp_types.Arm); err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(ilp32.String(), "      case BERBERIS_VK_STRUCTURE_TYPE_PLAIN_NODE:\n        continue;\n      default:\n        return false;") {
		t.Error("Only known structures may be passed on if layout may differ")
	}
}

func TestOutputStructuresAreUsedInPlace(t *testing.T) {
	// Like VkExternalComputeQueueDataParamsNV and VkCheckpointDataNV: one member for the callee and one pointer from it.
	output_type := testStruct("VkOutput", "",
		vulkan_xml.ExtendedField("input", cpp_types.UInt32TType, nil, nil),
		vulkan_xml.ExtendedField("pMarker", cpp_types.PointerType(cpp_types.VoidType), nil, nil))
	conversion := map[string]*NeededConvertor{
		"VkOutput": &NeededConvertor{need_base_convertor: true, need_array_convertor: true}}
	var out bytes.Buffer
	if err := printGuestStructPointerConversionsType(&out, "VkOutput", output_type, cpp_types.X86_64, cpp_types.Arm64, conversion); err != nil {
		t.Fatal(err)
	}
	if strings.Count(out.String(), "return ToHostAddr<VkOutput>(ToGuestAddr(new_value));") != 2 {
		t.Error("Output structure and array of output structures must be used in place")
	}
	if strings.Contains(out.String(), "origin_") {
		t.Error("Nothing should be copied back into the output structure")
	}
}

func TestAccelerationStructureGeometryIsUsedInPlace(t *testing.T) {
	name := "VkAccelerationStructureGeometryKHR"
	geometry_type := testStruct(name, "", vulkan_xml.ExtendedField("geometryType", cpp_types.UInt32TType, nil, nil))
	conversion := map[string]*NeededConvertor{name: &NeededConvertor{need_const_array_convertor: true}}
	var out bytes.Buffer
	if err := printGuestStructPointerConversionsType(&out, name, geometry_type, cpp_types.X86_64, cpp_types.Arm64, conversion); err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(out.String(), "return ToHostAddr<const VkAccelerationStructureGeometryKHR>(ToGuestAddr(new_value));") {
		t.Error("Acceleration structure geometry must be used in place")
	}
	if strings.Contains(out.String(), "std::nothrow") {
		t.Error("Acceleration structure geometry must not be copied")
	}
}
