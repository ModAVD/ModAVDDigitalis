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
from coverage import cpp_text, array, extra_tables, names, TABLE

LIBS = ("libc", "libm", "libandroid")
WIDTH = {"int8_t": 8, "uint8_t": 8, "uint16_t": 16, "int32_t": 32,
         "uint32_t": 32, "int64_t": 64, "uint64_t": 64, "size_t": 64}
SIMPLE = set(WIDTH) | {"void*", "float", "double"}
# Synthetic ABI cases add types without silently widening the pinned symbol catalog.
WIDTH.update({"int16_t": 16, "bool": 8})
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
            if set(params) - SIMPLE or result not in (SIMPLE | {"void"}):
                continue
            if len(params) > 32:
                continue  # larger signatures require a separately sized fixture
            key = f"forward:{lib}:{sym}"
            if key in found:
                raise ValueError(f"duplicate mock key {key}")
            found[key] = {"entry": key, "test": f"{lib}_{sym}", "expression": expression,
                          "args": params, "result": result}
    found.update(abi_rows())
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
uint64_t slots[64]{};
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


def source_for(row):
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
    body += ["}", f"TEST({SUITE}, {name}) {{"]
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
        body += ["    const std::vector<uint64_t> expected{" + ", ".join(expected) + "};",
                 rf'    std::printf("C_FORWARD\t{row["entry"]}\t{vector}\t%s\t%s\n", Hex(expected).c_str(), Hex(actual).c_str());',
                 "    EXPECT_EQ(expected, actual);", "  }"]
    body += ["}", ""]
    return "\n".join(body)


def prepare(top, out):
    api = top / "frameworks/libs/native_bridge_support/android_api"
    found = catalog(api)
    declared = selected()
    # Do not silently drop a signature or newly introduce an unreviewed row.
    if declared != found.keys():
        raise ValueError(f"Mock catalog changed; added={sorted(found.keys()-declared)} missing={sorted(declared-found.keys())}")
    rows = [found[key] for key in sorted(declared)]
    defs = top / "frameworks/libs/binary_translation/guest_abi/arm64"
    file = defs / "digitalis_ci_forward_mock_test.cc"
    file.write_text(HEADER + "\n".join(source_for(row) for row in rows) + "\n}  // namespace\n}  // namespace berberis\n")
    bp = defs / "Android.bp"
    text = bp.read_text()
    anchor = '        "trampoline_func_generator_test_arm64.cc",'
    if text.count(anchor) != 1:
        raise ValueError("Host test library structure changed")
    bp.write_text(text.replace(anchor, anchor + '\n        "digitalis_ci_forward_mock_test.cc",'))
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
    count = 1 + len(row["args"]) + (row["result"] != "void")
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
