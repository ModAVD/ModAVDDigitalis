#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Generate and execute the actual registered scalar forwarding templates.

The fake targets are compiled into the host test library, never the component.
They record arguments, count invocations and return exact independent values.
This covers stock GetTrampolineFunc rows with normal host-symbol lookup and
four independently named synthetic scalar ABI signatures;
custom thunks, chained overrides, callbacks, JNIEnv and returned structs stay
in the real pending inventory until dedicated cases measure them.
"""
import argparse
import json
import os
from pathlib import Path
import re
import struct
import subprocess as sp
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from coverage import cpp_text, array, extra_tables, names, TABLE, verify_deferred_inventory

# C7 normal scalar catalog: first group plus the five graphics libraries.
# Overrides, custom signatures and dynamic routes still need separate tests.
LIBS = ("libc", "libm", "libandroid",
        "libOpenMAXAL", "libOpenSLES", "libaaudio", "libamidi", "libandroid_runtime", "libbinder_ndk", "libcamera2ndk", "libjnigraphics", "libmediandk", "libnativehelper", "libnativewindow", "libneuralnetworks", "libwebviewchromium_plat_support",
        "libEGL", "libvulkan", "libGLESv1_CM", "libGLESv2", "libGLESv3")
WIDTH = {"int8_t": 8, "uint8_t": 8, "int16_t": 16, "uint16_t": 16, "int32_t": 32,
         "uint32_t": 32, "int64_t": 64, "uint64_t": 64, "size_t": 64}
SIMPLE = set(WIDTH) | {"void*", "float", "double"}
# Synthetic ABI cases add types without silently widening the pinned symbol catalog.
WIDTH.update({"bool": 8})
SUITE = "DISABLED_DigitalisForwardMock"
PATTERN = re.compile(r'^\s*\{"([A-Za-z0-9_]+)",\s*(GetTrampolineFunc<auto\(([^()]*)\)\s*->\s*([^<>]+)>\(\)),\s*reinterpret_cast<void\*>\(NULL\)\s*\},', re.M)


def selected():
    return names((HERE / "selected.txt").read_text(), "mock-selected")


def abi_rows():
    # The pinned three-library stock catalog has no double or spilled scalar
    # signatures. These synthetic calls exercise the same actual trampoline
    # template without claiming any additional exported function coverage.
    mixed = [t for _ in range(8) for t in ("int64_t", "double")]
    mixed += ["int8_t", "float", "uint8_t", "double", "int16_t", "uint16_t",
              "bool", "int32_t", "float", "void*"]
    specs = (
        ("double-scalar", ("double", "float", "uint32_t", "double", "void*"), "double"),
        ("stack-integers", ("int64_t",)*8 + ("uint64_t", "void*", "int32_t"), "uint64_t"),
        ("stack-floats", ("double", "float")*4 + ("double", "float", "double"), "double"),
        ("stack-mixed-narrow", mixed, "int16_t"),
    )
    result = {}
    for case, args, ret in specs:
        key = f"mock:abi:{case}"
        result[key] = {"entry": key, "test": "abi_" + case.replace("-", "_"),
                       "expression": f"GetTrampolineFunc<auto({', '.join(args)}) -> {ret}>()",
                       "args": list(args), "result": ret}
    return result


def argument_locations(args):
    # Independent AAPCS64 oracle for scalar/pointer arguments no larger than
    # eight bytes: there are separate x0-x7 and v0-v7 pools. On exhaustion use
    # successive 8-byte stack slots, in the original parameter order. Do not
    # consult the implementation's CallingConventions or GuestParamsValues.
    gp = fp = stack = 0
    for typ in args:
        if typ in {"float", "double"}:
            if fp < 8:
                yield "v", fp
                fp += 1
                continue
        else:
            if gp < 8:
                yield "x", gp
                gp += 1
                continue
        yield "stack", stack
        stack += 1


def integer_direct_args(args):
    # Independent reading of the ordinary scalar portion of the product's
    # typed ABI proof: no variadic, floating, narrow, callback, nested pointer
    # or aggregate argument, at most eight integer-class parameters. Other
    # special Vulkan typed array/dynamic routes are deliberately separate.
    return len(args) <= 8 and all(typ == "void*" or WIDTH.get(typ) in {32, 64}
                                  for typ in args)


def void_direct_candidate(row):
    return row["result"] == "void" and integer_direct_args(row["args"])


def return32_direct_candidate(row):
    return (row["result"] in {"int32_t", "uint32_t"} and bool(row["args"])
            and integer_direct_args(row["args"]))


def direct_rows(stock):
    """Normal void source candidates: sharing, or the real Vulkan-table rule.

    The ordinary stock table parser excludes explicit targets and overrides.
    Actual metadata is separately compiled and each selected emitter is run;
    real single-row Builder tests verify the library-specific selection.
    """
    groups = {}
    for key, row in stock.items():
        if void_direct_candidate(row):
            groups.setdefault((key.split(":")[1], tuple(row["args"])), []).append(row)
    result = {}
    for (lib, _), group in groups.items():
        if len(group) < 2 and lib != "libvulkan":
            continue
        group.sort(key=lambda row: row["entry"])
        for index, row in enumerate(group):
            key = "mock:direct:" + row["entry"].removeprefix("forward:")
            candidate = dict(row, entry=key, test="direct_" + row["test"], kind="direct")
            if len(group) > 1:
                peer = group[(index + 1) % len(group)]
                candidate.update(peer=peer["entry"], peer_expression=peer["expression"])
            else:
                candidate["vulkan_singleton"] = True
            result[key] = candidate
    return result


def direct_return32_rows(stock):
    # Build()'s scalar 32-bit direct-return rule is Vulkan-specific even for
    # one symbol. Derive candidates from the actual registered normal table.
    result = {}
    for row in stock.values():
        if row["entry"].startswith("forward:libvulkan:") and return32_direct_candidate(row):
            key = "mock:direct-return32:" + row["entry"].removeprefix("forward:")
            result[key] = dict(row, entry=key, test="direct_return32_" + row["test"],
                               kind="direct-return32")
    return result


def vulkan_metadata_source(rows):
    # Compile an independent oracle against the actual typed binding of every
    # normal Vulkan row, including those correctly excluded. A changed
    # product ABI eligibility rule fails instead of silently missing a case.
    source = ['#include <cstdint>', '#include "berberis/guest_abi/function_wrappers.h"',
              'namespace berberis { namespace {']
    for row in rows:
        expression = row["expression"]
        key = row["entry"]
        void = str(void_direct_candidate(row)).lower()
        ret32 = str(return32_direct_candidate(row)).lower()
        source.append(f'static_assert({expression}.direct.enabled() == {void}, "{key} void ABI");')
        source.append(f'static_assert({expression}.direct_return32.enabled() == {ret32}, "{key} return32 ABI");')
    return "\n".join(source + ["} }", ""])



# The five ordinary mapped native-activity functions only. Exact public API
# parameter types are independently checked against the pinned API JSON.
ACTIVITY_ARGS = {
    "ANativeActivity_finish": ["ANativeActivity*"],
    "ANativeActivity_hideSoftInput": ["ANativeActivity*", "uint32_t"],
    "ANativeActivity_setWindowFlags": ["ANativeActivity*", "uint32_t", "uint32_t"],
    "ANativeActivity_setWindowFormat": ["ANativeActivity*", "int32_t"],
    "ANativeActivity_showSoftInput": ["ANativeActivity*", "uint32_t"],
}
ACTIVITY_TYPES = {"struct ANativeActivity*": "ANativeActivity*",
                  "unsigned int32": "uint32_t", "int32": "int32_t"}


def activity_rows(api, overrides):
    proxy = api / "libandroid/proxy"
    table = array(cpp_text(api / "libandroid" / TABLE), "KnownTrampoline", "kKnownTrampolines")
    source = (proxy / "libandroid_trampolines.cc").read_text()
    abi = json.loads((proxy / "api_arm64.json").read_text())
    spec = re.findall(r"^template\s*<>\s*struct GuestAbi::GuestArgumentInfo<ANativeActivity\*>"
                      r"\s*:[^{]*\{.*?^\};", source, re.M | re.S)
    if len(spec) != 1:
        raise ValueError("Native-activity GuestArgumentInfo specialization changed")
    result = {}
    for symbol, args in ACTIVITY_ARGS.items():
        thunk = "DoCustomTrampoline_" + symbol
        registration = rf'\{{\s*"{symbol}"\s*,\s*{thunk}\s*,\s*reinterpret_cast<void\*>\(DoBadThunk\)\s*\}}'
        if len(re.findall(registration, table)) != 1 or symbol in overrides.get("libandroid", set()):
            raise ValueError(f"Native-activity registration changed: {symbol}")
        decl = abi["types"][abi["symbols"][symbol]["type"]]
        if (decl["kind"] != "function" or decl["has_variadic_args"] or decl["return_type"] != "void"
                or [ACTIVITY_TYPES.get(typ) for typ in decl["params"]] != args):
            raise ValueError(f"Native-activity API signature changed: {symbol}")
        wrapper = re.findall(rf"^void {thunk}\([^{{}}]*\)\s*\{{.*?^\}}",
                             source, re.M | re.S)
        if len(wrapper) != 1:
            raise ValueError(f"Missing/ambiguous native-activity wrapper: {symbol}")
        key = f"forward:libandroid:{symbol}"
        result[key] = {"entry": key, "test": "activity_" + symbol, "symbol": symbol,
                       "args": args, "result": "void", "kind": "activity", "thunk": thunk,
                       "source": wrapper[0], "specialization": spec[0]}
    return result


MAX_CASES_PER_TU = 64
GRAPHICS_LIBS = ("libEGL", "libvulkan", "libGLESv1_CM", "libGLESv2", "libGLESv3")
BUILDER_CASES = ("shared_a", "shared_b", "signed_peer", "unique", "explicit",
                 "float_arg", "float_peer", "nonvoid_a", "nonvoid_b",
                 "override", "singleton", "missing",
                 "vulkan_void", "other_void", "vulkan_return32", "other_return32")


def builder_rows():
    # Independent ordinary synthetic library symbols; each actual Builder
    # choice and target value receives its own named receipt.
    return {f"mock:builder:{case}": {"entry": f"mock:builder:{case}",
                                      "test": f"builder_{case}", "kind": "builder",
                                      "args": [],
                                      "result": ("uint64_t" if case in {"nonvoid_a", "nonvoid_b"} else
                                                 "uint32_t" if case in {"vulkan_return32", "other_return32"} else "void")}
            for case in BUILDER_CASES}


def fixture_chunks(rows, kind=None, limit=MAX_CASES_PER_TU):
    """Bound each generated C++ translation unit, in deterministic key order."""
    if limit < 1:
        raise ValueError("Invalid generated source shard size")
    found = sorted((row for row in rows if row.get("kind") == kind),
                   key=lambda row: row["entry"])
    return [found[i:i + limit] for i in range(0, len(found), limit)]


def graphics_library(row):
    # The catalog has already checked the actual source registration, including
    # the exact type and override exclusion. Neither ABI synthetic cases nor
    # custom/Builder cases enter these shareable normal and direct groups.
    entry = row["entry"]
    for lib in GRAPHICS_LIBS:
        if entry.startswith((f"forward:{lib}:", f"mock:direct:{lib}:", f"mock:direct-return32:{lib}:")):
            return lib
    return None


def signature_group(row):
    lib = graphics_library(row)
    if lib is None or row.get("kind") not in {None, "direct", "direct-return32"}:
        raise ValueError(f"Not an ordinary graphics fixture: {row['entry']}")
    return (lib, row.get("kind") or "ordinary", tuple(row["args"]), row["result"],
            row["expression"], row.get("peer_expression", ""))


def graphics_fixture_chunks(rows, kind=None, limit=MAX_CASES_PER_TU):
    """Bound each TU and keep identical source signatures adjacent.

    Fixture bodies may be shared only for the exact same library, ordinary
    or direct kind, actual registered expression and typed signature (and
    direct peer expression). Each per-name GTest still runs both fresh values
    and emits its own raw receipt. A group that exceeds the TU limit is split.
    """
    if limit < 1:
        raise ValueError("Invalid generated source shard size")
    found = sorted((row for row in rows if graphics_library(row) and row.get("kind") == kind),
                   key=lambda row: (signature_group(row), row["entry"]))
    return [found[i:i + limit] for i in range(0, len(found), limit)]


def catalog(api):
    bt = api.parent.parent / "binary_translation"
    _, overrides = extra_tables(bt)
    found = {}
    for lib in LIBS:
        table = cpp_text(api / lib / TABLE)
        body = array(table, "KnownTrampoline", "kKnownTrampolines")
        for sym, expression, args, result in PATTERN.findall(body):
            if sym in overrides.get(lib, set()):
                continue
            params = [] if args.strip() in {"", "void"} else [arg.strip() for arg in args.split(",")]
            result = result.strip()
            if set(params) - SIMPLE or result not in (SIMPLE | {"void"}) or len(params) > 32:
                if lib == "libvulkan":
                    raise ValueError(f"Unclassified normal Vulkan ABI row: {sym}")
                continue  # larger or non-scalar signatures need dedicated fixtures
            key = f"forward:{lib}:{sym}"
            if key in found:
                raise ValueError(f"duplicate mock key {key}")
            found[key] = {"entry": key, "test": f"{lib}_{sym}", "expression": expression,
                          "args": params, "result": result}
    found.update(direct_rows(found))
    found.update(direct_return32_rows({key: row for key, row in found.items() if key.startswith("forward:")}))
    found.update(activity_rows(api, overrides))
    found.update(abi_rows())
    found.update(builder_rows())
    return found


def value(typ, index, vector, result=False):
    """Return typed host literal and independent architectural bit pattern."""
    if typ == "bool":
        return ("true", "1ULL") if vector else ("false", "0ULL")
    if typ == "void*":
        literal = "static_cast<void*>(nullptr)" if not vector else f"static_cast<void*>(&slots[{index}])"
        return literal, f"ToGuestAddr({literal})" if result else f"Encode({literal})"
    if typ in {"float", "double"}:
        number = 0.0 if not vector else -(index + 1) * 1.25
        bits = int.from_bytes(struct.pack("<f" if typ == "float" else "<d", number), "little")
        width = 32 if typ == "float" else 64
        return f"std::bit_cast<{typ}>(uint{width}_t{{0x{bits:x}ULL}})", f"0x{bits:x}ULL"
    width = WIDTH[typ]
    signed = typ.startswith("int")
    if typ == "int64_t":
        # Distinguish correct 64-bit values from truncation followed by sign
        # extension. Both high words carry data and the low-word sign is
        # deliberately opposite the full signed value.
        number = (0x1234567880000010 + index if not vector
                  else 0xfedcba9870000010 + index - (1 << 64))
    else:
        number = 0 if not vector else -(index + 13) if signed else ((1 << (width-1)) + index + 3)
    literal = f"static_cast<{typ}>({number}{'LL' if signed else 'ULL'})"
    # Host recorder records exactly the declared width. AArch64 narrow
    # integer results are required to materialize W0, including sign extension.
    bits = number & ((1 << (32 if result and signed and width < 32 else width)) - 1)
    return literal, f"0x{bits:x}ULL"


HEADER = r'''
// SPDX-License-Identifier: Apache-2.0
// Generated only in the CI host test tree. Not part of the component.
#include <bit>
#include <cstdint>
#include <cstdio>
#include <sstream>
#include <string>
#include <type_traits>
#include <vector>
#include "gtest/gtest.h"
#include "berberis/guest_abi/function_wrappers.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state.h"
namespace berberis {
namespace {
[[maybe_unused]] uint64_t slots[64]{};
std::vector<uint64_t> observed;
uint64_t calls;
int vector_id;
template <typename T> uint64_t Encode(T v) {
  if constexpr (std::is_pointer_v<T>) return reinterpret_cast<uintptr_t>(v);
  else if constexpr (std::is_same_v<T, bool>) return v ? 1 : 0;
  else if constexpr (std::is_same_v<T, float>) return std::bit_cast<uint32_t>(v);
  else if constexpr (std::is_same_v<T, double>) return std::bit_cast<uint64_t>(v);
  else return static_cast<std::make_unsigned_t<T>>(v);
}
std::string Hex(const std::vector<uint64_t>& values) {
  std::ostringstream stream;
  for (uint64_t value : values) stream << std::hex << value << ',';
  return stream.str();
}
'''


def source_for(row, shared=False):
    args, ret = row["args"], row["result"]
    name = row["test"]
    params = ", ".join(f"{typ} a{i}" for i, typ in enumerate(args))
    return_index = 40 if len(args) > 12 else 12
    body = [f"{ret} Fake_{name}({params}) {{",
            "  ++calls;",
            "  observed = {" + ", ".join(f"Encode(a{i})" for i in range(len(args))) + "};"]
    if ret != "void":
        r0, _ = value(ret, return_index, 0, True)
        r1, _ = value(ret, return_index, 1, True)
        body.append(f"  return vector_id ? {r1} : {r0};")
    body += ["}", (f"[[gnu::noinline]] void Run_{name}(const char* entry) {{" if shared
                    else f"TEST({SUITE}, {name}) {{")]
    for vector in (0, 1):
        body += ["  {", "    ProcessState state{};",
                 "    alignas(16) uint64_t stack[32]{};",
                 "    for (auto& slot : stack) slot = 0x1122334455667788ULL;",
                 "    state.cpu.sp = ToGuestAddr(stack);",
                 "    for (unsigned r = 0; r < 8; ++r) {",
                 "      state.cpu.x[r] = 0xddaabbcc98765432ULL;",
                 "      state.cpu.v[r] = static_cast<__uint128_t>(0xabcdef0123456789ULL);",
                 "    }",
                 f"    vector_id = {vector}; calls = 0; observed.clear();"]
        expected = ["1ULL"]
        for i, (typ, (location, offset)) in enumerate(zip(args, argument_locations(args))):
            literal, bits = value(typ, i, vector)
            expected.append(bits)
            raw = f"ToGuestAddr({literal})" if typ == "void*" else bits
            # Poison unused high bits of narrow register and stack arguments.
            width = 32 if typ == "float" else WIDTH.get(typ, 64)
            if width < 64:
                raw = f"({raw} | (0xddaabbcc98765432ULL & ~0x{(1 << width)-1:x}ULL))"
            if location == "v":
                body.append(f"    state.cpu.v[{offset}] = static_cast<__uint128_t>({raw})"
                            " | (static_cast<__uint128_t>(0xabcdef0123456789ULL) << 64);")
            elif location == "x":
                body.append(f"    state.cpu.x[{offset}] = {raw};")
            else:
                body.append(f"    stack[{offset}] = {raw};")
        body += [f"    const auto trampoline = {row['expression']};",
                 f"    trampoline(std::bit_cast<void*>(&Fake_{name}), &state);",
                 "    std::vector<uint64_t> actual{calls};",
                 "    actual.insert(actual.end(), observed.begin(), observed.end());"]
        if ret != "void":
            _, bits = value(ret, return_index, vector, True)
            expected.append(bits)
            if ret == "float":
                body.append("    actual.push_back(static_cast<uint32_t>(state.cpu.v[0]));")
            elif ret == "double":
                body.append("    actual.push_back(static_cast<uint64_t>(state.cpu.v[0]));")
            elif ret == "void*":
                body.append("    actual.push_back(state.cpu.x[0]);")
            else:
                body.append("    actual.push_back(state.cpu.x[0]);")
        receipt = (rf'    std::printf("C_FORWARD\t%s\t{vector}\t%s\t%s\n", entry, Hex(expected).c_str(), Hex(actual).c_str());'
                   if shared else
                   rf'    std::printf("C_FORWARD\t{row["entry"]}\t{vector}\t%s\t%s\n", Hex(expected).c_str(), Hex(actual).c_str());')
        body += ["    const std::vector<uint64_t> expected{" + ", ".join(expected) + "};",
                 receipt, "    EXPECT_EQ(expected, actual);", "  }"]
    body += ["}", ""]
    return "\n".join(body)


def source_for_direct(row, shared=False):
    # Reuse the production typed binding and generated adaptor, but pass
    # only an in-process fake target with ordinary scalar/pointer arguments.
    # No real graphics, allocator, thread, or platform-service entry is called.
    args, name = row["args"], row["test"]
    params = ", ".join(f"{typ} a{i}" for i, typ in enumerate(args))
    argc = len(args)
    mask = sum(1 << i for i, typ in enumerate(args) if typ == "void*" or WIDTH[typ] == 64)
    peer_expression = row.get("peer_expression")
    if not peer_expression and not row.get("vulkan_singleton"):
        raise ValueError(f"Unpaired non-Vulkan direct case: {row['entry']}")
    full_registers = graphics_library(row) == "libvulkan"
    register_count = "kNumGuestRegs" if full_registers else "8"
    body = [f"void Fake_{name}({params}) {{",
            "  ++calls;",
            "  observed = {" + ", ".join(f"Encode(a{i})" for i in range(argc)) + "};",
            "}", (f"[[gnu::noinline]] void Run_{name}(const char* entry) {{" if shared
                    else f"TEST({SUITE}, {name}) {{"),
            f"  const auto binding = {row['expression']};",
            f"  ASSERT_TRUE(binding.direct.enabled());",
            f"  ASSERT_EQ({argc}, binding.direct.argc);",
            f"  ASSERT_EQ({mask}, binding.direct.wide_mask);"]
    if peer_expression:
        body += [f"  const auto peer = {peer_expression};", "  ASSERT_EQ(binding.func, peer.func);"]
    proof = "binding.func == peer.func" if peer_expression else "binding.direct.enabled()"
    for vector in (0, 1):
        body += ["  {", "    ThreadState state{};",
                 "    uint32_t guest_pc = 0, return_pc = 0;",
                 f"    uint64_t before[{register_count}]{{}};",
                 f"    for (unsigned r = 0; r < {register_count}; ++r) state.cpu.x[r] = 0x1122334455667788ULL + r;",
                 "    calls = 0; observed.clear();"]
        if full_registers:
            body += ["    alignas(16) uint64_t stack[2]{};",
                     "    state.cpu.sp = ToGuestAddr(stack);",
                     "    const auto original_sp = state.cpu.sp;",
                     "    SetLinkRegister(state.cpu, ToGuestAddr(&return_pc));"]
        expected = [f"{argc}ULL", f"{mask}ULL", "1ULL", "1ULL", "1ULL", "1ULL"]
        for i, typ in enumerate(args):
            literal, bits = value(typ, i, vector)
            expected.append(bits)
            raw = f"ToGuestAddr({literal})" if typ == "void*" else bits
            if WIDTH.get(typ) == 32:
                raw = f"({raw} | 0xddaabbcc00000000ULL)"
            body.append(f"    state.cpu.x[{i}] = {raw};")
        body += [f"    for (unsigned r = 0; r < {register_count}; ++r) before[r] = state.cpu.x[r];",
                 "    MachineCode machine_code;",
                 f"    GenDirectVoidTrampolineAdaptor(&machine_code, ToGuestAddr(&guest_pc),",
                 (f'      AsHostCode(Fake_{name}), entry, binding.direct);' if shared else
                  f'      AsHostCode(Fake_{name}), "{name}", binding.direct);'),
                 "    ScopedExecRegion exec(&machine_code);",
                 "    SetLinkRegister(state.cpu, ToGuestAddr(&return_pc));",
                 "    TestingRunGeneratedCode(&state, exec.get(), ToGuestAddr(&return_pc));",
                 ("    bool unchanged = original_sp == state.cpu.sp;" if full_registers else "    bool unchanged = true;"),
                 f"    for (unsigned r = 0; r < {register_count}; ++r) unchanged &= before[r] == state.cpu.x[r];",
                 "    std::vector<uint64_t> actual{binding.direct.argc, binding.direct.wide_mask,",
                 f"      static_cast<uint64_t>({proof}), calls,",
                 "      static_cast<uint64_t>(state.cpu.insn_addr == ToGuestAddr(&return_pc)),",
                 "      static_cast<uint64_t>(unchanged)};",
                 "    actual.insert(actual.end(), observed.begin(), observed.end());",
                 "    const std::vector<uint64_t> expected{" + ", ".join(expected) + "};",
                 (rf'    std::printf("C_FORWARD\t%s\t{vector}\t%s\t%s\n", entry, Hex(expected).c_str(), Hex(actual).c_str());'
                  if shared else
                  rf'    std::printf("C_FORWARD\t{row["entry"]}\t{vector}\t%s\t%s\n", Hex(expected).c_str(), Hex(actual).c_str());'),
                 "    EXPECT_EQ(expected, actual);", "  }"]
    body += ["}", ""]
    return "\n".join(body)


def source_for_return32(row, shared=False):
    """Measure the real typed 32-bit result adaptor with owned scalar targets.

    The test target returns a 64-bit machine value with deliberate nonzero
    upper bits. This is used only through the emitted ABI adaptor, never
    through an incompatible C++ function-pointer call. SysV leaves upper
    return bits unspecified for a 32-bit result; the guest must still see
    the exact zero-extended W0 representation.
    """
    args, name, ret = row["args"], row["test"], row["result"]
    if not return32_direct_candidate(row):
        raise ValueError(f"Invalid return32 fixture: {row['entry']}")
    argc = len(args)
    mask = sum(1 << i for i, typ in enumerate(args) if typ == "void*" or WIDTH[typ] == 64)
    params = ", ".join(f"{typ} a{i}" for i, typ in enumerate(args))
    body = [f"uint64_t Fake_{name}({params}) {{",
            "  ++calls;",
            "  observed = {" + ", ".join(f"Encode(a{i})" for i in range(argc)) + "};",
            "  return vector_id ? 0xddaabbcc80000013ULL : 0x1122334412345678ULL;",
            "}", (f"[[gnu::noinline]] void Run_{name}(const char* entry) {{" if shared
                    else f"TEST({SUITE}, {name}) {{"),
            f"  const auto binding = {row['expression']};",
            "  ASSERT_FALSE(binding.direct.enabled());",
            "  ASSERT_TRUE(binding.direct_return32.enabled());",
            f"  ASSERT_EQ({argc}, binding.direct_return32.argc);",
            f"  ASSERT_EQ({mask}, binding.direct_return32.wide_mask);"]
    for vector in (0, 1):
        body += ["  {", "    ThreadState state{};",
                 "    uint32_t guest_pc = 0, return_pc = 0;",
                 "    alignas(16) uint64_t stack[2]{};",
                 "    uint64_t before[kNumGuestRegs]{};",
                 "    for (unsigned r = 0; r < kNumGuestRegs; ++r) state.cpu.x[r] = 0x1122334455667788ULL + r;",
                 "    state.cpu.sp = ToGuestAddr(stack);",
                 "    const auto original_sp = state.cpu.sp;",
                 "    SetLinkRegister(state.cpu, ToGuestAddr(&return_pc));",
                 f"    vector_id = {vector}; calls = 0; observed.clear();"]
        expected = [f"{argc}ULL", f"{mask}ULL", "1ULL", "1ULL", "1ULL", "1ULL",
                    "0x80000013ULL" if vector else "0x12345678ULL"]
        for i, typ in enumerate(args):
            literal, bits = value(typ, i, vector)
            expected.append(bits)
            raw = f"ToGuestAddr({literal})" if typ == "void*" else bits
            if WIDTH.get(typ) == 32:
                raw = f"({raw} | 0xddaabbcc00000000ULL)"
            body.append(f"    state.cpu.x[{i}] = {raw};")
        body += ["    for (unsigned r = 0; r < kNumGuestRegs; ++r) before[r] = state.cpu.x[r];",
                 "    MachineCode machine_code;",
                 "    GenDirectReturn32TrampolineAdaptor(&machine_code, ToGuestAddr(&guest_pc),",
                 (f'      AsHostCode(Fake_{name}), entry, binding.direct_return32);' if shared else
                  f'      AsHostCode(Fake_{name}), "{name}", binding.direct_return32);'),
                 "    ScopedExecRegion exec(&machine_code);",
                 "    TestingRunGeneratedCode(&state, exec.get(), ToGuestAddr(&return_pc));",
                 "    bool unchanged = original_sp == state.cpu.sp;",
                 "    for (unsigned r = 1; r < kNumGuestRegs; ++r) unchanged &= before[r] == state.cpu.x[r];",
                 "    std::vector<uint64_t> actual{binding.direct_return32.argc, binding.direct_return32.wide_mask,",
                 "      static_cast<uint64_t>(binding.direct_return32.enabled()), calls,",
                 "      static_cast<uint64_t>(state.cpu.insn_addr == ToGuestAddr(&return_pc)),",
                 "      static_cast<uint64_t>(unchanged), state.cpu.x[0]};",
                 "    actual.insert(actual.end(), observed.begin(), observed.end());",
                 "    const std::vector<uint64_t> expected{" + ", ".join(expected) + "};",
                 (rf'    std::printf("C_FORWARD\t%s\t{vector}\t%s\t%s\n", entry, Hex(expected).c_str(), Hex(actual).c_str());'
                  if shared else
                  rf'    std::printf("C_FORWARD\t{row["entry"]}\t{vector}\t%s\t%s\n", Hex(expected).c_str(), Hex(actual).c_str());'),
                 "    EXPECT_EQ(expected, actual);", "  }"]
    body += ["}", ""]
    return "\n".join(body)


def shared_graphics_source(chunk):
    """Reuse the unchanged typed two-vector body, never its measurement.

    GTest cases remain individually named, each launched in an isolated
    process by run() below, each recording both fresh expected/actual vectors.
    No name is credited from a peer's execution.
    """
    groups = {}
    seen = set()
    for row in chunk:
        if row["entry"] in seen:
            raise ValueError(f"Duplicate graphics fixture: {row['entry']}")
        seen.add(row["entry"])
        groups.setdefault(signature_group(row), []).append(row)
    body = []
    for group in groups.values():
        representative = group[0]
        renderer = {"direct": source_for_direct, "direct-return32": source_for_return32}.get(
            representative.get("kind"), source_for)
        body.append(renderer(representative, shared=True))
        for row in group:
            body.append(f'TEST({SUITE}, {row["test"]}) {{ Run_{representative["test"]}("{row["entry"]}"); }}')
    return "\n".join(body)


def source_for_activity(row):
    # Compile the actual selected source function, not a reconstruction:
    # its original HostCode parameter is ignored and the call resolves to the
    # fixture's exact-type ordinary host target in the same private namespace.
    args, symbol = row["args"], row["symbol"]
    params = ", ".join(f"{typ} a{i}" for i, typ in enumerate(args))
    body = [f"void {symbol}({params}) {{", "  ++calls;",
            "  observed = {" + ", ".join(f"Encode(a{i})" for i in range(len(args))) + "};",
            "}", row["source"], f"TEST({SUITE}, {row['test']}) {{"]
    for vector in (0, 1):
        body += ["  {", "    ProcessState state{};",
                 "    Guest_ANativeActivity guest{};",
                 f"    auto* host = reinterpret_cast<ANativeActivity*>(&slots[{10 + vector}]);",
                 "    guest.host_native_activity = host;",
                 f"    guest.instance = ToGuestAddr(&slots[{20 + vector}]);",
                 "    state.cpu.x[0] = ToGuestAddr(&guest);",
                 "    calls = 0; observed.clear();"]
        expected = ["1ULL", "Encode(host)"]
        for i, typ in enumerate(args[1:], 1):
            _, bits = value(typ, i, vector)
            expected.append(bits)
            body.append(f"    state.cpu.x[{i}] = {bits} | 0xddaabbcc00000000ULL;")
        body += [f"    {row['thunk']}(nullptr, &state);",
                 "    std::vector<uint64_t> actual{calls};",
                 "    actual.insert(actual.end(), observed.begin(), observed.end());",
                 "    const std::vector<uint64_t> expected{" + ", ".join(expected) + "};",
                 rf'    std::printf("C_FORWARD\t{row["entry"]}\t{vector}\t%s\t%s\n", Hex(expected).c_str(), Hex(actual).c_str());',
                 "    EXPECT_EQ(expected, actual);", "  }"]
    body += ["}", ""]
    return "\n".join(body)


def activity_source(rows):
    if not rows:
        raise ValueError("No active native-activity fixtures")
    specs = {row["specialization"] for row in rows}
    if len(specs) != 1:
        raise ValueError("Conflicting native-activity specializations")
    return ('#include "berberis/guest_abi/function_wrappers.h"\n'
            '#include "berberis/guest_abi/guest_params.h"\n'
            '#include "berberis/native_activity/native_activity.h"\n'
            'namespace berberis {\n' + next(iter(specs)) + '\n}\n'
            + HEADER.replace("int vector_id;\n", "")
            + "\n".join(source_for_activity(row) for row in rows)
            + "\n}  // namespace\n}  // namespace berberis\n")


DIRECT_HEADER = r'''
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)
#include "berberis/assembler/machine_code.h"
#include "berberis/code_gen_lib/gen_adaptor.h"
#include "berberis/guest_abi/guest_arguments.h"
#include "berberis/test_utils/scoped_exec_region.h"
#include "berberis/test_utils/testing_run_generated_code.h"
'''


def verify_inventory(found, declared=None, deferred_path=None):
    if declared is None:
        declared = selected()
    if deferred_path is None:
        deferred_path = HERE / "deferred.tsv"
    return verify_deferred_inventory(found, declared, deferred_path)


def add_direct_test_source(text, filenames=("digitalis_ci_direct_forward_test.cc",)):
    # The pinned 0052 patch adds an arm64-specific test module beside the
    # upstream combined ARM/ARM64 module, both with the same source line.
    # Only the actual berberis_arm64_host_tests dependency may be changed.
    module = '    name: "libberberis_code_gen_lib_arm64_unit_tests",'
    if text.count(module) != 1:
        raise ValueError("Generated-code ARM64 host test module changed")
    before, tail = text.split(module)
    body, end, rest = tail.partition("\n}\n")
    anchor = '    srcs: ["code_gen_lib_test.cc"],'
    if not end or body.count(anchor) != 1:
        raise ValueError("Generated-code ARM64 host test library structure changed")
    if len(set(filenames)) != len(filenames) or any(not re.fullmatch(r"digitalis_ci_direct_forward_\w+\.cc", name)
                                                    for name in filenames):
        raise ValueError("Invalid direct fixture source names")
    sources = '    srcs: ["code_gen_lib_test.cc"' + "".join(f', "{name}"' for name in filenames) + '],'
    body = body.replace(anchor, sources)
    return before + module + body + end + rest


def edit_module(text, name, edit):
    marker = f'    name: "{name}",'
    if text.count(marker) != 1:
        raise ValueError(f"Missing test module {name}")
    before, tail = text.split(marker)
    body, end, rest = tail.partition("\n}\n")
    if not end:
        raise ValueError(f"Unterminated test module {name}")
    return before + marker + edit(body) + end + rest


def add_to_test_module(body, anchor, entries):
    if body.count(anchor) != 1 or any(entry in body for entry in entries):
        raise ValueError(f"Unexpected test module anchor {anchor!r}")
    return body.replace(anchor, anchor + "".join("\n        " + entry for entry in entries))


def add_builder_host_link(top):
    # A host-only fake shared library supplies real dlsym targets; this changes
    # only the actual host-test executable's build definition in CI's tree.
    bp = top / "frameworks/libs/binary_translation/Android.bp"
    def edit(body):
        body = add_to_test_module(body, '        "liblog",', ['"libdigitalis_ci_builder_targets",'])
        if re.search(r"^    ldflags\s*:", body, re.M):
            raise ValueError("Unexpected host test linker flags")
        # Host glibc requires a loading mode. The test-only wrapper adds LAZY
        # only for this fixture's ordinary dlopen if the Android builder omits it.
        anchor = '    defaults: ["berberis_guest_agnostic_defaults"],'
        if body.count(anchor) != 1:
            raise ValueError("Unexpected ARM64 host tests defaults")
        return body.replace(anchor, anchor + '\n    ldflags: ["-Wl,--wrap=dlopen"],')
    bp.write_text(edit_module(bp.read_text(), "berberis_arm64_host_tests", edit))


def prepare(top, out):
    api = top / "frameworks/libs/native_bridge_support/android_api"
    found = catalog(api)
    declared = selected()
    deferred = verify_inventory(found, declared)
    print(f"Mock catalog: {len(declared)} selected, {len(deferred)} deferred")
    rows = [found[key] for key in sorted(declared)]
    defs = top / "frameworks/libs/binary_translation/guest_abi/arm64"
    ordinary_files = []
    legacy = [row for row in rows if graphics_library(row) is None]
    for i, chunk in enumerate(fixture_chunks(legacy)):
        name = f"digitalis_ci_forward_mock_{i:02}.cc"
        (defs / name).write_text(HEADER + "\n".join(source_for(row) for row in chunk)
                                 + "\n}  // namespace\n}  // namespace berberis\n")
        ordinary_files.append(name)
    graphics_ordinary = graphics_fixture_chunks(rows)
    for i, chunk in enumerate(graphics_ordinary):
        name = f"digitalis_ci_forward_graphics_{i:02}.cc"
        (defs / name).write_text(HEADER + shared_graphics_source(chunk)
                                 + "\n}  // namespace\n}  // namespace berberis\n")
        ordinary_files.append(name)
    normal_vulkan = [row for row in rows if row["entry"].startswith("forward:libvulkan:")]
    (defs / "digitalis_ci_vulkan_binding_inventory_test.cc").write_text(vulkan_metadata_source(normal_vulkan))
    ordinary_files.append("digitalis_ci_vulkan_binding_inventory_test.cc")
    activities = [row for row in rows if row.get("kind") == "activity"]
    if activities:
        (defs / "digitalis_ci_activity_forward_test.cc").write_text(activity_source(activities))
        ordinary_files.append("digitalis_ci_activity_forward_test.cc")
    builders = [row for row in rows if row.get("kind") == "builder"]
    if builders:
        for name in ("builder_test.cc", "builder_targets.cc"):
            (defs / ("digitalis_ci_" + name)).write_text((HERE / name).read_text())
        ordinary_files.append("digitalis_ci_builder_test.cc")
    bp = defs / "Android.bp"
    def edit(body):
        body = add_to_test_module(body, '        "trampoline_func_generator_test_arm64.cc",',
                                  [f'"{name}",' for name in ordinary_files])
        headers = []
        if activities:
            headers.extend(['"libberberis_native_activity_headers",', '"jni_headers",'])
        if builders:
            headers.append('"libberberis_proxy_loader_headers",')
        return add_to_test_module(body, '        "berberis_test_utils_headers",', headers)
    text = edit_module(bp.read_text(), "libberberis_guest_abi_arm64_unit_tests", edit)
    if builders:
        if 'name: "libdigitalis_ci_builder_targets"' in text:
            raise ValueError("Duplicate host builder fixture target")
        text += """
cc_library_shared {
    name: "libdigitalis_ci_builder_targets",
    host_supported: true,
    device_supported: false,
    srcs: ["digitalis_ci_builder_targets.cc"],
}
"""
        add_builder_host_link(top)
    bp.write_text(text)
    # The emitter and existing generated-code runner live in a different
    # host-test library. Keep all generated fixtures out of shipping targets.
    defs = top / "frameworks/libs/binary_translation/cpu_emulation/code_gen_lib"
    direct_files = []
    for i, chunk in enumerate(fixture_chunks(legacy, "direct")):
        name = f"digitalis_ci_direct_forward_{i:02}.cc"
        (defs / name).write_text(DIRECT_HEADER + HEADER.replace("int vector_id;\n", "")
                                 + "\n".join(source_for_direct(row) for row in chunk)
                                 + "\n}  // namespace\n}  // namespace berberis\n#endif\n")
        direct_files.append(name)
    graphics_direct = graphics_fixture_chunks(rows, "direct")
    for i, chunk in enumerate(graphics_direct):
        name = f"digitalis_ci_direct_forward_graphics_{i:02}.cc"
        (defs / name).write_text(DIRECT_HEADER + HEADER.replace("int vector_id;\n", "")
                                 + shared_graphics_source(chunk)
                                 + "\n}  // namespace\n}  // namespace berberis\n#endif\n")
        direct_files.append(name)
    print("Ordinary graphics: "
          f"{sum(len(chunk) for chunk in graphics_ordinary)} named scalar cases / "
          f"{sum(len({signature_group(row) for row in chunk}) for chunk in graphics_ordinary)} shared bodies; "
          f"{sum(len(chunk) for chunk in graphics_direct)} named direct cases / "
          f"{sum(len({signature_group(row) for row in chunk}) for chunk in graphics_direct)} shared bodies")
    graphics_return32 = graphics_fixture_chunks(rows, "direct-return32")
    for i, chunk in enumerate(graphics_return32):
        name = f"digitalis_ci_direct_forward_return32_{i:02}.cc"
        (defs / name).write_text(DIRECT_HEADER + HEADER + shared_graphics_source(chunk)
                                 + "\n}  // namespace\n}  // namespace berberis\n#endif\n")
        direct_files.append(name)
    print(f"Vulkan source candidates: {sum(row['entry'].startswith('mock:direct:libvulkan:') for row in rows)} void / "
          f"{sum(len(chunk) for chunk in graphics_return32)} return32")
    bp = defs / "Android.bp"
    bp.write_text(add_direct_test_source(bp.read_text(), direct_files))
    print(f"Generated {len(ordinary_files)} guest ABI and {len(direct_files)} direct-adaptor test translation units")
    out.write_text(json.dumps(rows, indent=2) + "\n")



def parse_case(raw, row):
    expected, actual = [], []
    seen = set()
    for line in raw.splitlines():
        if not line.startswith("C_FORWARD\t"):
            continue
        cols = line.split("\t")
        if (len(cols) != 5 or cols[1] != row["entry"] or cols[2] not in {"0", "1"}
                or cols[2] in seen or not re.fullmatch(r"(?:[0-9a-f]+,)+", cols[3])
                or not re.fullmatch(r"(?:[0-9a-f]+,)+", cols[4])):
            raise ValueError(f"Malformed/duplicate mock receipt: {line}")
        seen.add(cols[2])
        expected.append([int(x, 16) for x in cols[3].rstrip(",").split(",")])
        actual.append([int(x, 16) for x in cols[4].rstrip(",").split(",")])
    count = (10 + (row["result"] != "void") if row.get("kind") == "builder" else
             (7 if row.get("kind") == "direct-return32" else
              6 if row.get("kind") == "direct" else 1 + (row["result"] != "void")) + len(row["args"]))
    if seen != {"0", "1"} or any(len(x) != count for x in expected + actual):
        raise ValueError("Missing or incomplete measured mock values")
    return expected, actual


def run(root, manifest, out):
    rows = json.loads(manifest.read_text())
    out.mkdir(parents=True, exist_ok=True)
    (out / "manifest.json").write_text(json.dumps(rows, indent=2) + "\n")
    if {r["entry"] for r in rows} != selected() or len(rows) != len(selected()):
        raise ValueError("Mock manifest differs from the declared catalog")
    binary = root / "bin/berberis_arm64_host_tests"
    env = dict(os.environ, LD_LIBRARY_PATH=str(root / "lib64"))
    bad = []
    statuses = {}
    for row in rows:
        full_name = f"{SUITE}.{row['test']}"
        log = out / (row["test"] + ".txt")
        try:
            proc = sp.run([str(binary), "--gtest_color=no", "--gtest_also_run_disabled_tests",
                           f"--gtest_filter={full_name}"], cwd=binary.parent, env=env,
                          text=True, errors="replace", stdout=sp.PIPE, stderr=sp.STDOUT, timeout=30)
            log.write_text(proc.stdout)
            exp, actual = parse_case(proc.stdout, row)
            if (proc.returncode != 0 or exp != actual
                    or not re.search(r"^\[\s*OK\s*\] " + re.escape(full_name) + r" \(", proc.stdout, re.M)):
                raise ValueError(f"mock mismatch or test exit {proc.returncode}")
            statuses[row["entry"]] = "observed"
        except (ValueError, OSError, sp.SubprocessError) as error:
            if not log.is_file():
                log.write_text(str(error))
            statuses[row["entry"]] = "error"
            bad.append(f"{row['entry']}: {error}")
    (out / "statuses.json").write_text(json.dumps(statuses, indent=2) + "\n")
    print(f"Mock forwards: {len(rows)-len(bad)}/{len(rows)}")
    for failure in bad:
        print(failure, file=sys.stderr)
    return bool(bad)


def receipts(directory):
    rows = json.loads((directory / "manifest.json").read_text())
    states = json.loads((directory / "statuses.json").read_text())
    if ({r["entry"] for r in rows} != selected() or len(rows) != len(selected())
            or states.keys() != selected()):
        raise ValueError("Missing/duplicate mock inventory or statuses")
    result = []
    for row in rows:
        key = row["entry"]
        try:
            raw = (directory / (row["test"] + ".txt")).read_text()
            expected, actual = parse_case(raw, row)
            if not re.search(r"^\[\s*OK\s*\] " + re.escape(f"{SUITE}.{row['test']}") + r" \(", raw, re.M):
                raise ValueError("Actual GTest success record absent")
            result.append({"entry": key, "status": states[key], "expected": expected, "actual": actual})
        except (ValueError, OSError) as exc:
            result.append({"entry": key, "status": "error", "expected": None,
                           "actual": None, "diagnostic": str(exc)})
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="action", required=True)
    prep = sub.add_parser("prepare")
    prep.add_argument("top", type=Path)
    prep.add_argument("manifest", type=Path)
    execute = sub.add_parser("run")
    execute.add_argument("root", type=Path)
    execute.add_argument("manifest", type=Path)
    execute.add_argument("out", type=Path)
    args = parser.parse_args()
    if args.action == "prepare":
        prepare(args.top, args.manifest)
    else:
        raise SystemExit(run(args.root.resolve(), args.manifest, args.out))
