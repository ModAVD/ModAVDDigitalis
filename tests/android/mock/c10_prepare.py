#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Generate ordinary Vulkan typed-host fixtures in the ephemeral CI source tree.

The checked-in metadata is an independently reduced Android17 vk.xml catalog.
The generated cases use flat, named members, bounded, owned top-level arrays
and known chain nodes; c10_vk_unknown.cc adds a chain with an unknown one.
No actual driver, platform service or invalid pointer.
"""
import argparse
import collections
import json
from pathlib import Path
import re
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
sys.path.insert(0, str(HERE))
from coverage import names
from c9_receipts import add_test_module, write_sources, write_plan
from dynamic_forwarding import source_prefix, VULKAN_GEN
from custom_forwarding import insert

import c10_complex as COMPLEX
import c10_special_calls as SPECIAL_CALLS
from c10_vulkan_bridge import bridge_sources

FLAT_GROUPS = ("vk0", "vk1", "vk2")
CASE_GROUPS = FLAT_GROUPS + ("vkcb", "glcb") + COMPLEX.GROUPS + SPECIAL_CALLS.GROUPS
COMPILE_GROUPS = {
    "vkflat": FLAT_GROUPS,
    "vxearly": COMPLEX.GROUPS[:3],
    "vxlate": COMPLEX.GROUPS[3:],
    "vkspecial": ("vkcb","vkm","vkdebug","vkd","vka","vko","vkandroid","vkunknown","vkahb"),
    "glpair2": ("glcb","gx2"),
    "glpair3": ("eglx","gx3"),
}
GROUPS = tuple(COMPILE_GROUPS)
META = json.loads((HERE / "c10-vulkan.json").read_text())
TYPES = META["types"]
CHAINS = META["chains"]
INPUT_CHAINS = {"VkPhysicalDeviceImageFormatInfo2", "VkPhysicalDeviceSurfaceInfo2KHR", "VkDepthBiasInfoEXT"}
ROWS = META["commands"]
NAME = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
C9_ANGLE = {
    "proc:egl:glFramebufferMemorylessPixelLocalStorageANGLE",
    "proc:egl:glFramebufferTexturePixelLocalStorageANGLE",
}


def rows_for(group):
    return [r for r in ROWS if FLAT_GROUPS[r["group"]] == group]


def public_name(t):
    if not NAME.fullmatch(t):
        raise ValueError(f"Bad public type name {t}")
    return "::" + t if t.startswith("Vk") else t


def members(t):
    return TYPES.get(t, {}).get("members")


def header(t):
    return next((m["stype"] for m in members(t) or [] if m.get("stype")), None)


def domain(t):
    values = TYPES.get(t, {}).get("domain", [])
    if not isinstance(values, list) or not all(re.fullmatch(r"-?\d+", v) for v in values):
        raise ValueError(f"Invalid public domain {t}")
    return "{" + ",".join(f"{int(v) & ((1<<64)-1)}ULL" for v in values) + "}"


GRAPHICS_PREFIXES = ("proc:vulkan:", "forward:libvulkan:", "proc:egl:",
                     "forward:libGLESv2:", "forward:libGLESv3:")


def excluded_graphics(lines):
    # #93 relocates each platform-specific Vulkan key as an exact row.
    # Do not expand an unknown prefix or count-only rule as evidence.
    result = set()
    for line in lines.splitlines():
        if not line or line.startswith("#"):
            continue
        cols = line.split("\t")
        key = cols[0]
        if not key.startswith(GRAPHICS_PREFIXES):
            continue
        if (len(cols) != 4 or "*" in key or cols[1:3] != ["1", "-"] or
                not cols[3].strip() or key in result):
            raise ValueError(f"Invalid exact C10 not-tested platform row: {key}")
        result.add(key)
    return result


def check_catalog_partition(catalog, pending, checked, excluded):
    actual = {k for k in pending if k.startswith(GRAPHICS_PREFIXES)}
    # A candidate moves to the checked list once it has been measured. The two
    # glGetVkProcAddrNV entries stand on a unit test of the product instead.
    registered = {k for k in checked if k in catalog and catalog[k][2].startswith(("candidate-", "host-test"))}
    if registered & pending:
        raise ValueError("A C10 candidate is both checked and pending")
    if excluded & (pending | checked):
        raise ValueError("A C10 platform key occurs in multiple coverage lists")
    if any(k not in catalog or catalog[k][1] != "platform-specific" for k in excluded):
        raise ValueError("A C10 candidate or unrelated graphics key was excluded")
    if not C9_ANGLE <= (pending | checked) or C9_ANGLE & pending & checked:
        raise ValueError("Prior C9 ANGLE entries must occur in exactly one ledger")
    if set(catalog) != (actual | excluded | registered | C9_ANGLE):
        raise ValueError("Current pending/checked/excluded graphics inventory changed")


def validate_catalog():
    pending = names((HERE.parent / "not-yet-tested.txt").read_text(), "pending")
    checked = names((HERE.parent / "checked.txt").read_text(), "checked")
    excluded_path = HERE.parent / "not-tested.tsv"
    excluded = excluded_graphics(excluded_path.read_text() if excluded_path.exists() else "")
    catalog = {}
    for line in (HERE / "c10-inventory.tsv").read_text().splitlines():
        if line.startswith("#") or not line:
            continue
        key, product, public, state = line.split("\t")
        if key in catalog or not all((product, public, state)):
            raise ValueError(f"Invalid per-key C10 classification: {key}")
        catalog[key] = (product, public, state)
    check_catalog_partition(catalog, pending, checked, excluded)
    keys = [r["key"] for r in ROWS]
    if len(keys) != len(set(keys)) or set(keys) != {
            k for k, v in catalog.items() if v[2] == "candidate-flat-fields"}:
        raise ValueError("C10 candidates/classification disagree")
    callbacks=set().union(*(set(v) for v in CALLBACK_CASES.values()))
    if callbacks != {k for k,v in catalog.items() if v[2] == "candidate-ordinary-callback"} or callbacks & set(keys):
        raise ValueError("Callback inventory differs from C10 candidate plan")
    complex_keys=COMPLEX.validate()
    if complex_keys != {k for k,v in catalog.items() if v[2]=="candidate-nested-fields"} or complex_keys & (callbacks | set(keys)):
        raise ValueError("Additional nested/allocator candidate inventory differs")
    special_keys=SPECIAL_CALLS.validate()
    if special_keys != {k for k,v in catalog.items() if v[2]=="candidate-special-calls"} or special_keys & (complex_keys | callbacks | set(keys)):
        raise ValueError("Additional special call candidate inventory differs")
    if not SPECIAL_CALLS.scenario_entries() <= special_keys | complex_keys | callbacks | set(keys):
        raise ValueError("A C10 scenario does not belong to a candidate")
    for r in ROWS:
        if not NAME.fullmatch(r["name"]) or r["key"].rsplit(":", 1)[-1] != r["name"]:
            raise ValueError("C10 candidate identity changed")
        if r["route"] not in ("direct", "instance", "device") or r["group"] not in range(3):
            raise ValueError("Invalid normal Vulkan route")
        by_name = {a["name"]: a for a in r["args"]}
        if len(by_name) != len(r["args"]):
            raise ValueError("Duplicate declared parameter")
        for a in r["args"]:
            if a.get("len") and (a["len"] not in by_name or
                                 by_name[a["len"]]["base"] != "uint32_t"):
                raise ValueError(f"Unbounded public count: {r['key']}")
            if a["constant"] and not a["pointer"]:
                raise ValueError(f"Const public array must be passed as a pointer: {r['key']}")
            if a.get("fixed_count") not in (None,2) or (a.get("fixed_count") and
                    (not a["pointer"] or not a["constant"] or a.get("len"))):
                raise ValueError(f"Invalid fixed public input count: {r['key']}")
            if a["pointer"] and a["base"] == "void":
                raise ValueError("Opaque dynamic memory not part of this cohort")
            public_name(a["base"])
    return catalog


def fill_value(t, expression, pattern, cursor, small=False):
    if members(t):
        return f"Fields<{public_name(t)}>::Fill({expression},{pattern},{cursor});"
    return f"Scalar({expression},{pattern},{cursor},{domain(t)},{str(small).lower()});"


def read_value(t, expression, out):
    if members(t):
        return f"Fields<{public_name(t)}>::Read({expression},{out});"
    return f"{out}.push_back(Bits({expression}));"


def structures():
    # Emit dependency-ordered specializations: aliases were reduced to
    # their public canonical structure names in the metadata.
    output = ['#pragma once', '#include "digitalis_ci_c10_common.h"',
              'namespace berberis::c10 {']
    emitted = set()

    def emit(t):
        if t in emitted or not members(t):
            return
        emitted.add(t)
        ms = members(t)
        for m in ms:
            emit(m["type"])
        typ = public_name(t)
        output.extend([f"template<> struct Fields<{typ}> {{",
                       f"static void Fill({typ}& x,Pattern p,unsigned& slot) {{",
                       "(void)x;(void)p;(void)slot;"])
        for m in ms:
            field = m["name"]
            if not NAME.fullmatch(field):
                raise ValueError("Invalid public member name")
            if field == "pNext":
                continue  # explicit owned known-chain model attaches this.
            if m.get("stype"):
                if not NAME.fullmatch(m["stype"]):
                    raise ValueError("Invalid public sType constant")
                # Android native-buffer sType constants are macros whose
                # public expansion already supplies a cast.
                prefix="" if m["stype"] in ("VK_STRUCTURE_TYPE_GRALLOC_USAGE_INFO_ANDROID",
                                           "VK_STRUCTURE_TYPE_GRALLOC_USAGE_INFO_2_ANDROID") else "::"
                output.append(f"x.{field}={prefix}{m['stype']};")
            elif m.get("array"):
                output.append(f"Each(x.{field},[&](auto& e){{{fill_value(m['type'],'e','p','slot')}}});")
                if m["type"] == "char":
                    output.append(f"x.{field}[std::size(x.{field})-1]=0;")
            else:
                small = any(n in field.lower() for n in ("count", "index", "level", "layer"))
                output.append(fill_value(m["type"], f"x.{field}", "p", "slot", small))
        output.extend(["}", f"static void Read(const {typ}& x,Words& w) {{","(void)x;(void)w;"])
        for m in ms:
            field = m["name"]
            if field == "pNext":
                output.append("w.push_back(x.pNext!=nullptr);")
            elif m.get("array"):
                output.append(f"Each(x.{field},[&](const auto& e){{{read_value(m['type'],'e','w')}}});")
            else:
                output.append(read_value(m["type"], f"x.{field}", "w"))
        output.extend(["}", f"static void Header(const {typ}& x,Words& w) {{","(void)x;(void)w;"])
        for m in ms:
            if m["name"] == "pNext":
                output.append("w.push_back(x.pNext!=nullptr);")
            elif m.get("stype"):
                output.append("w.push_back(Bits(x.sType));")
        output.extend(["}", "};"])

    for t in sorted(TYPES):
        emit(t)

    # These are the only non-null chains used in this cohort. The pinned
    # public registry explicitly names the root in each node's structextends.
    # No unknown/malformed node. The traversal checks each recognized sType
    # before reading the typed node, and records the exact final tail.
    for root, chain in CHAINS.items():
        typ = public_name(root)
        output += [f"template<> struct Chain<{typ}> {{", f"static constexpr unsigned nodes={len(chain)};"]
        for i, t in enumerate(chain):
            output.append(f"Block<{public_name(t)}> n{i};")
        output += [f"void Attach({typ}& x,unsigned count,Pattern p,unsigned& slot) {{",
                   "x.pNext=nullptr;"]
        for i, t in enumerate(chain):
            output += [f"Fields<{public_name(t)}>::Fill(n{i}.data[0],p,slot);",
                       f"n{i}.data[0].pNext=nullptr;"]
        for i in reversed(range(len(chain))):
            prev = "x" if i == 0 else f"n{i-1}.data[0]"
            output.append(f"if(count>{i}) {prev}.pNext=&n{i}.data[0];")
        output += ["}"]
        for method in ("Shape", "Read", "Output"):
            update = method == "Output"
            if update and root in INPUT_CHAINS:
                continue  # these public pNext fields are const input chains
            params = "Pattern p,unsigned& slot," if update else "Words& w,"
            output += [f"static void {method}({' ' if update else 'const '}{typ}& x,{params}unsigned count) {{",
                       f"{'void*' if update else 'const void*'} next=x.pNext;"]
            for i,t in enumerate(chain):
                node = public_name(t)
                shape = header(t)
                output.append(f"if(count>{i}){{")
                output.append(f"const bool present=ReadNode<{node}>(next,::{shape});")
                if not update:
                    output.append("w.push_back(present);")
                output.append("if(!present)return;")
                output.append(f"auto& v=*static_cast<{' ' if update else 'const '}{node}*>(next);")
                if update:
                    output.append(f"Fields<{node}>::Fill(v,p,slot);")
                else:
                    output.append(f"Fields<{node}>::{'Header' if method=='Shape' else 'Read'}(v,w);")
                output.append("next=v.pNext;}")
            if not update:
                output.append("w.push_back(next==nullptr);")
            else:
                output.append("(void)next;")
            output.append("}")
        output += ["void Guard(Words& w) const {"]
        for i in range(len(chain)):
            output.append(f"n{i}.Guard(w);")
        output.extend(["}", "};"])
    return "\n".join(output+["}  // namespace berberis::c10",""])


def counts(row):
    args = row["args"]
    by_name = {a["name"]: i for i,a in enumerate(args)}
    groups = collections.defaultdict(list)
    for i,a in enumerate(args):
        if a.get("len"):
            groups[by_name[a["len"]]].append(i)
    spec = {}
    for n, arr in groups.items():
        count = args[n]
        zero = str(count.get("optional","")).split(",")[0] == "true" if not count["pointer"] else all(
            str(args[i].get("optional","")).split(",")[0] == "true" for i in arr)
        spec[n] = (zero, tuple(arr))
    return spec


def n_expr(row, slot, obj):
    a = row["args"][slot]
    if a.get("fixed_count"):
        return f"{a['fixed_count']}u"
    if not a.get("len"):
        return "1u"
    n = next(i for i,v in enumerate(row["args"]) if v["name"] == a["len"])
    return f"{obj}a{n}" + (".data[0]" if row["args"][n]["pointer"] else "")


def route(row):
    if row["route"] == "direct":
        return "Global"
    if row["route"] == "device":
        return "Device"
    if row["args"] and row["args"][0]["type"] in ("VkInstance", "VkPhysicalDevice"):
        return "Instance"
    return "Global"


def variations(row):
    return 3 if counts(row) or any(a["base"] in CHAINS for a in row["args"]) else 1


def chain_count(a):
    t = a["base"]
    return f"std::min<unsigned>(variation,Chain<{public_name(t)}>::nodes)" if t in CHAINS else "0u"


def parameter(a):
    return ("const " if a["constant"] and a["pointer"] else "") + public_name(a["type"]) + ("*" if a["pointer"] else "")


def _case_specs(group):
    suite = "DISABLED_DigitalisC10"+group
    if group in COMPLEX.GROUPS:return COMPLEX.specs(group)
    if group in SPECIAL_CALLS.GROUPS:return SPECIAL_CALLS.specs(group)
    if group in CALLBACK_CASES:
        return {key:{"test":suite+"."+test,"vectors":6 if group=="vkcb" else 2}
                for key,test in CALLBACK_CASES[group].items()}
    return {r["key"]: {"test": f"{suite}.c{ROWS.index(r)}", "vectors": 2*variations(r)}
            for r in rows_for(group)}


# Controls alter real owned typed inputs, keeping the oracle unchanged.
# A field and array-element control use an ordinary, nonzero bounded
# offset; the chain control passes a shorter, still public legal chain.
CONTROLS = {
    "field": ("forward:libvulkan:vkCmdNextSubpass2", "subpass"),
    "array": ("forward:libvulkan:vkBindBufferMemory2", "offset"),
    "chain": ("forward:libvulkan:vkGetPhysicalDeviceFeatures2", "chain"),
}
def controls_for(group):
    result = {}
    for label,(key,fault) in CONTROLS.items():
        row = next(r for r in ROWS if r["key"] == key)
        if FLAT_GROUPS[row["group"]] == group:
            result[f"negative:c10_{label}"] = (row, fault)
    return result


def _negative_specs(group):
    if group in COMPLEX.GROUPS:return COMPLEX.negatives(group)
    if group in SPECIAL_CALLS.GROUPS:return SPECIAL_CALLS.negatives(group)
    if group=="vkcb":
        return {"negative:c10_allocator_swap":{"test":"DISABLED_DigitalisC10vkcb.negative_allocator_swap","vectors":4,"fault":"callback-swap"}}
    if group=="glcb":
        return {"negative:c10_debug_swap":{"test":"DISABLED_DigitalisC10glcb.negative_debug_swap","vectors":2,"fault":"callback-swap"}}
    return {k: {"test": "DISABLED_DigitalisC10"+group+"."+k.split(":")[1],
                "vectors":2*variations(r), "fault":fault}
            for k,(r,fault) in controls_for(group).items()}


def _combined_specs(group, getter):
    result = {}
    for case_group in COMPILE_GROUPS[group]:
        rows = getter(case_group)
        if result.keys() & rows.keys():
            raise ValueError(f"Duplicate ordinary C10 case: {case_group}")
        result.update(rows)
    return result


def case_specs(group):
    return _combined_specs(group, _case_specs)


def negative_specs(group):
    return _combined_specs(group, _negative_specs)


def emit_case(row, group, key, test, fault=None):
    args = row["args"]
    grp = counts(row)
    result = public_name(row["result"])
    sig = ", ".join(f"{parameter(a)} h{i}" for i,a in enumerate(args))
    nvar = variations(row)
    # Each source chunk has its own anonymous namespace. The key and explicit
    # direct/proc route still identify one distinct GTest and fake target.
    ident = ROWS.index(row)
    ns = "fixture_" + str(ident) + ("_"+fault if fault else "")
    o = [f"namespace {ns} {{", "unsigned seed,variation;", "Words host;", "unsigned calls;",
         "struct Data {"]
    for i,a in enumerate(args):
        t = public_name(a["base"])
        o.append(f"{'Block<'+t+'>' if a['pointer'] else t} a{i}{{}};")
        if a["pointer"] and a["base"] in CHAINS:
            o.append(f"std::array<Chain<{t}>,3> chain{i}{{}};")
    o += ["void Init() {", "Pattern p{seed,0};", "(void)p;"]
    for i,a in enumerate(args):
        t = public_name(a["base"])
        o.append(f"{{unsigned slot={1+400*i};")
        if a["pointer"]:
            o.append(f"for(auto& x:a{i}.data){{{fill_value(a['base'],'x','p','slot')}}}")
            if a["base"] in CHAINS:
                o.append(f"for(unsigned j=0;j<3;++j)chain{i}[j].Attach(a{i}.data[j],{chain_count(a)},p,slot);")
        else:
            o.append(fill_value(a["base"], f"a{i}", "p", "slot"))
        o.append("}")
        if i in grp:
            zero,_ = grp[i]
            target = f"a{i}" + (".data[0]" if a["pointer"] else "")
            o.append(f"{target}=Count(variation,{str(zero).lower()},{i});")
    o += ["}", "Words Before() const {", "Words w{1};"] # fake invocation count inferred independently
    for i,a in enumerate(args):
        t = public_name(a["base"])
        if not a["pointer"]:
            o.append(f"w.push_back(Bits(a{i}));")
            continue
        n = n_expr(row,i,"")
        o += [f"{{const unsigned n={n};w.insert(w.end(),{{n!=0,n}});",
              "for(unsigned j=0;j<n;++j){"]
        if a["constant"] or i in grp:
            o.append(read_value(a["base"], f"a{i}.data[j]", "w"))
        else:
            o.append(f"Fields<{t}>::Header(a{i}.data[j],w);")
        if a["base"] in CHAINS:
            o.append(f"Chain<{t}>::{'Read' if a['constant'] else 'Shape'}(a{i}.data[j],w,{chain_count(a)});")
        o += ["}}"]
    o += ["return w;", "}", "void Output() {", "Pattern p{seed,1};", "(void)p;"]
    # Output arrays must use the original capacity before updating the
    # in/out count pointer. A count-only query writes the sole count slot.
    for i,a in enumerate(args):
        if not a["pointer"] or a["constant"] or i in grp:
            continue
        t = public_name(a["base"])
        n = n_expr(row,i,"")
        o += [f"{{unsigned slot={1+400*i};const unsigned n={n};",
              f"for(unsigned j=0;j<n;++j){{{fill_value(a['base'], f'a{i}.data[j]', 'p','slot') }"]
        if a["base"] in CHAINS:
            o.append(f"Chain<{t}>::Output(a{i}.data[j],p,slot,{chain_count(a)});")
        o += ["}}"]
    for i,(zero, arr) in grp.items():
        if args[i]["pointer"] and not args[i]["constant"]:
            o.append(f"if(a{i}.data[0]==0)a{i}.data[0]=2;")
    o += ["}", "Words After() const {", "Words w;"]
    for i,a in enumerate(args):
        if a["pointer"]:
            t = public_name(a["base"])
            o += [f"a{i}.Guard(w);",
                  f"for(const auto& x:a{i}.data){{{read_value(a['base'],'x','w')}}}"]
            if a["base"] in CHAINS:
                o += [f"for(unsigned j=0;j<3;++j)Chain<{t}>::Read(a{i}.data[j],w,{chain_count(a)});",
                      f"for(const auto& chain:chain{i})chain.Guard(w);"]
        else:
            o.append(f"w.push_back(Bits(a{i}));")
    o += ["return w;", "}", "};", f"{result} Fake({sig}) {{",
          "++calls;host={calls};"]
    # Read each linked count before output. Non-null count pointers are
    # ordinary ABI inputs for every selected enumeration query.
    for i,(zero,arr) in grp.items():
        count = args[i]
        val = f"h{i}" if not count["pointer"] else f"(h{i}?*h{i}:4u)"
        o.append(f"const unsigned count{i}={val};")
    # Reject unexpected length without following it. This is a local
    # fixture health guard, not a malformed-input test.
    for i,a in enumerate(args):
        t = public_name(a["base"])
        if not a["pointer"]:
            o.append(f"host.push_back(Bits(h{i}));")
            continue
        n = f"{a.get('fixed_count',1)}u"
        if a.get("len"):
            ref = next(j for j,v in enumerate(args) if v["name"]==a["len"])
            n=f"count{ref}"
        o += [f"{{const unsigned n={n};host.insert(host.end(),{{h{i}!=nullptr,n}});",
              f"if(h{i} && n<=3)for(unsigned j=0;j<n;++j){{"]
        if a["constant"] or i in grp:
            o.append(read_value(a["base"], f"h{i}[j]", "host"))
        else:
            o.append(f"Fields<{t}>::Header(h{i}[j],host);")
        if a["base"] in CHAINS:
            o.append(f"Chain<{t}>::{'Read' if a['constant'] else 'Shape'}(h{i}[j],host,{chain_count(a)});")
        o += ["}}"]
    o += ["Pattern p{seed,1};", "(void)p;"]
    for i,a in enumerate(args):
        if not a["pointer"] or a["constant"] or i in grp:
            continue
        t = public_name(a["base"])
        n="1u"
        if a.get("len"):
            ref=next(j for j,v in enumerate(args) if v["name"]==a["len"])
            n=f"count{ref}"
        o += [f"{{unsigned slot={1+400*i};const unsigned n={n};",
              f"if(h{i} && n<=3)for(unsigned j=0;j<n;++j){{{fill_value(a['base'],f'h{i}[j]','p','slot')}"]
        if a["base"] in CHAINS:
            o.append(f"Chain<{t}>::Output(h{i}[j],p,slot,{chain_count(a)});")
        o += ["}}"]
    for i,(zero,arr) in grp.items():
        if args[i]["pointer"] and not args[i]["constant"]:
            o.append(f"if(h{i} && count{i}==0)*h{i}=2;")
    o += [f"return Result<{result}>(p);", "}",
          f"static_assert(std::is_same_v<decltype(&Fake),::PFN_{row['name']}>);",
          f"TEST(DISABLED_DigitalisC10{group},{test}) {{",
          "InitBerberis();",
          f"for(seed=0;seed<2;++seed)for(variation=0;variation<{nvar};++variation){{",
          "host.clear();calls=0;Data expected,guest;expected.Init();guest.Init();",
          "Words want=expected.Before();expected.Output();",
          "(void)expected;"]
    if fault == "offset":
        # At least one real owned element is present in all required-count
        # variants; change only the offset passed through the wrapper.
        off = next(i for i,a in enumerate(args) if a["base"]=="VkBindBufferMemoryInfo")
        o.append(f"guest.a{off}.data[0].memoryOffset+=16;")
    elif fault == "subpass":
        off=next(i for i,a in enumerate(args) if a["base"]=="VkSubpassBeginInfo")
        o.append(f"guest.a{off}.data[0].contents=guest.a{off}.data[0].contents==::VK_SUBPASS_CONTENTS_INLINE?::VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS:::VK_SUBPASS_CONTENTS_INLINE;".replace(":::"," : ::"))
    elif fault == "chain":
        off=next(i for i,a in enumerate(args) if a["base"]=="VkPhysicalDeviceFeatures2")
        o += ["{unsigned slot=400;Pattern p{seed,0};",
              f"guest.chain{off}[0].Attach(guest.a{off}.data[0],variation==0?1:variation-1,p,slot);}}"]
    elif fault is not None:
        raise ValueError(fault)
    o += ["Frame frame;"]
    for i,a in enumerate(args):
        if a["pointer"]:
            n=n_expr(row,i,"guest.")
            o.append(f"frame.Put({n}?guest.a{i}.data.data():nullptr);")
        else:
            o.append(f"frame.Put(guest.a{i});")
    direct=row["route"]=="direct"
    rt=route(row)
    handle="0" if direct or rt=="Global" else "Bits(handles.at(16380).data())"
    o += [f"const auto target=Bits(&Fake);const uintptr_t handle={handle};",
          f"auto lookup=Lookup(\"{row['name']}\",target,Route::{rt},handle,{str(direct).lower()});",
          "const bool invoked=lookup.pc==target && frame.Invoke(lookup.pc);",
          f"Words e{{{0 if direct else 1},1,handle,target,1}};Append(e,Frame::ExpectedEntry());",
          f"e.push_back(ExpectedResult<{result}>(Pattern{{seed,1}}));e.push_back(want.size());Append(e,want);Append(e,expected.After());",
          "Words observed{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,invoked};",
          f"Append(observed,frame.entry);observed.push_back(frame.Result<{result}>());",
          "observed.push_back(host.size());Append(observed,host);Append(observed,guest.After());",
          f"Receipt(\"{key}\",seed*{nvar}+variation,e,observed);",
          "}", "}", f"}}  // namespace {ns}"]
    return "\n".join(o)


# Named callback cases are deliberately independent of the flat structure
# generator. The ordinary GL debug signatures and the five conventional
# Vulkan allocator callback types each have a real guest target.
CALLBACK_CASES = {
    "vkcb": {
        **{f"forward:libvulkan:vk{op}{kind}": f"fwd_{op.lower()}_{kind.lower()}"
           for kind in ("Fence","Event","Semaphore") for op in ("Create","Destroy")},
        **{f"proc:vulkan:vk{op}{kind}": f"proc_{op.lower()}_{kind.lower()}"
           for kind in ("Fence","Event","Semaphore") for op in ("Create","Destroy")},
    },
    "glcb": {
        "forward:libGLESv2:glDebugMessageCallback":"gles2_debug",
        "forward:libGLESv3:glDebugMessageCallback":"gles3_debug",
        "proc:egl:glDebugMessageCallback":"proc_debug",
        "proc:egl:glDebugMessageCallbackAMD":"proc_debug_amd",
        "proc:egl:glDebugMessageCallbackARB":"proc_debug_arb",
        "proc:egl:glDebugMessageCallbackKHR":"proc_debug_khr",
    },
}


def callback_sources(bt,api,group):
    cc=(HERE/"remaining_callback_common.h").read_text()
    cc=insert(cc,"void OrdinaryReceipt(","[[maybe_unused]] void OrdinaryReceipt(")
    files={
        "digitalis_ci_c9_common.h":(HERE/"c9_common.h").read_text(),
        "digitalis_ci_c9_proc_common.h":(HERE/"c9_proc_common.h").read_text(),
        "digitalis_ci_c10_common.h":(HERE/"c10_common.h").read_text(),
        "digitalis_ci_remaining_callback_common.h":cc,
    }
    if group=="vkcb":
        table=(api/"libvulkan/proxy/trampolines_arm64_to_x86_64-inl.h").read_text()
        custom=json.loads((api/"libvulkan/proxy/custom_trampolines_arm64_to_x86_64.json").read_text())["symbols"]
        for key in CALLBACK_CASES[group]:
            n=key.rsplit(":",1)[1]
            if key.startswith("forward:"):
                m=re.search(r'\{"'+re.escape(n)+r'"\s*,\s*([^,\n]+)',table)
                if not m or m[1].strip()!="DoCustomTrampolineWithThunk_"+n:
                    raise ValueError(f"Vulkan allocator direct row changed: {n}")
            elif custom.get(n,{}).get("call_method")!="custom_trampoline_with_thunk":
                raise ValueError(f"Vulkan allocator lookup row changed: {n}")
        files["digitalis_ci_c10_vk_callback.cc"]=(HERE/"c10_vk_callback.cc").read_text()
        return files
    elif group=="glcb":
        rows=[]
        for lib in ("libGLESv2","libGLESv3"):
            table=(api/lib/"proxy/trampolines_arm64_to_x86_64-inl.h").read_text()
            m=re.search(r'\{"glDebugMessageCallback",\s*(GetTrampolineFunc<.*?>\(\)),\s*reinterpret_cast',table)
            if not m:
                raise ValueError(f"Missing ordinary typed direct GL debug row: {lib}")
            rows.append(m[1])
        if rows[0]!=rows[1]:
            raise ValueError("The two direct GL registry rows differ")
        table=(api/"libEGL/proxy/opengl_trampolines-inl.h").read_text()
        for key in CALLBACK_CASES[group]:
            n=key.rsplit(":",1)[1]
            # The AMD row has no hand-written wrapper.
            wrapper=(r'GetTrampolineFunc<void\(void \(\*\)\(uint32_t, uint32_t, uint32_t, uint32_t, intptr_t, '
                     r'const char\*, void\*\), void\*\)>\(\)' if n.endswith("AMD") else
                     "DoCustomTrampolineWithThunk_"+re.escape(n))
            if key.startswith("proc:") and not re.search(r'\{"'+re.escape(n)+r'"\s*,\s*'+wrapper+r'\s*,',table):
                raise ValueError(f"Ordinary GL debug lookup row changed: {n}")
        egl=source_prefix((api/"libEGL/proxy/egl_trampolines.cc").read_text(),
                          "}  // namespace\n}  // namespace berberis")
        egl=insert(egl,"HostCode WrapEglGuestFunction(","[[maybe_unused]] HostCode WrapEglGuestFunction(")
        extra=(bt/"android_api/digitalis_extra_proxy/digitalis_extra_libegl_trampolines.cc").read_text()
        extra=insert(extra,'REGISTER_DIGITALIS_EXTRA_TRAMPOLINE_OVERRIDES("libEGL.so", kDigitalisLibEGLOverrides)',
                     "// Test locally through the actual override row.")
        bridge=insert((HERE/"c9_egl_bridge.cc").read_text(),"// @UPSTREAM_EGL@",egl)
        bridge=insert(bridge,"// @EXTRA_EGL@",extra)
        bridge+='\n#include "digitalis_ci_c10_common.h"\nnamespace berberis::c10 {\n'
        bridge+='GuestAddr Direct(const char* name,uintptr_t target) {\n'
        bridge+=(f'if(std::strcmp(name,"glDebugMessageCallback")==0){{WrapHostFunctionImpl(reinterpret_cast<void*>(target),'
                 f'{rows[0]},name);return static_cast<GuestAddr>(target);}}\n')
        bridge+='return 0;\n}\n}\n'
        files["digitalis_ci_c10_gl_callback.cc"]=(HERE/"c10_gl_callback.cc").read_text()
    else:
        raise ValueError(group)
    files["digitalis_ci_c10_cb_bridge.cc"]=bridge
    return files

def _case_fixture_sources(bt, api, group, catalog):
    if group in COMPLEX.GROUPS:return COMPLEX.fixture_sources(bt,api,group,catalog)
    if group in SPECIAL_CALLS.GROUPS:return SPECIAL_CALLS.fixtures(bt,api,group)
    if group in CALLBACK_CASES:
        return callback_sources(bt,api,group)
    table = (api/"libvulkan/proxy/trampolines_arm64_to_x86_64-inl.h").read_text()
    custom = json.loads((api/"libvulkan/proxy/custom_trampolines_arm64_to_x86_64.json").read_text())["symbols"]
    rows = rows_for(group)
    for r in rows:
        n = r["name"]
        if r["route"] == "direct":
            match = re.search(r'\{"'+re.escape(n)+r'"\s*,\s*([^,\n]+)',table)
            if not match or match[1].strip() != "DoCustomTrampolineWithThunk_"+n:
                raise ValueError(f"Actual ordinary direct Vulkan wrapper changed: {n}")
        else:
            actual_kind=custom.get(n,{}).get("call_method","ordinary/generated")
            if not catalog[r["key"]][0].endswith(";"+actual_kind):
                raise ValueError(f"Actual ordinary dynamic Vulkan wrapper changed: {n}")
    files = {
        "digitalis_ci_c9_common.h": (HERE/"c9_common.h").read_text(),
        "digitalis_ci_c9_proc_common.h": (HERE/"c9_proc_common.h").read_text(),
        "digitalis_ci_c10_common.h": (HERE/"c10_common.h").read_text(),
        "digitalis_ci_c10_structures.h": structures(),

    }
    for i,start in enumerate(range(0,len(rows),12)):
        chunk=rows[start:start+12]
        sources=['#include "digitalis_ci_c10_structures.h"', 'namespace berberis::c10 {']
        for r in chunk:
            sources.append(emit_case(r,group,r["key"],"c"+str(ROWS.index(r))))
        if i==0:
            for k,(r,fault) in controls_for(group).items():
                sources.append(emit_case(r,group,k,k.split(":")[1],fault))
        files[f"digitalis_ci_c10_{i}.cc"]="\n".join(sources+["}",""])
    return files


def fixture_sources(bt, api, group):
    catalog=validate_catalog()
    # Check that every legacy case subgroup appears exactly once, not
    # merely that the matrix's total count happens to be unchanged.
    assigned = [g for groups in COMPILE_GROUPS.values() for g in groups]
    if len(assigned)!=len(set(assigned)) or set(assigned)!=set(CASE_GROUPS):
        raise ValueError("Ordinary C10 compilation groups are not a partition")
    files = {}
    direct = set()
    named_extra = set()
    for case_group in COMPILE_GROUPS[group]:
        for name, source in _case_fixture_sources(bt,api,case_group,catalog).items():
            if name.endswith(".cc"):
                name = "digitalis_ci_c10_"+case_group+"_"+name.removeprefix("digitalis_ci_c10_")
            if name in files and files[name] != source:
                raise ValueError(f"Different shared fixture definitions: {name}")
            files[name] = source
        if case_group in FLAT_GROUPS or case_group in COMPLEX.GROUPS:
            rows = rows_for(case_group) if case_group in FLAT_GROUPS else COMPLEX.rows_for(case_group)
            direct.update(r["name"] for r in rows if r["route"]=="direct")
            named_extra.update(r["name"] for r in rows if r["route"]=="direct" and r.get("extra"))
        elif case_group=="vkcb":
            direct.update(key.rsplit(":",1)[1] for key in CALLBACK_CASES[case_group] if key.startswith("forward:"))
        elif case_group in ("vkm","vkdebug","vkd","vka","vko","vkandroid"):
            direct.update(key.rsplit(":",1)[1] for key in SPECIAL_CALLS.CASES[case_group] if key.startswith("forward:"))
            if case_group=="vkm":
                direct.add("vkAllocateCommandBuffers")  # ordinary lifecycle setup for vkBeginCommandBuffer
            if case_group=="vkandroid":
                named_extra.update(("vkGetAndroidHardwareBufferPropertiesANDROID","vkGetMemoryAndroidHardwareBufferANDROID"))
        elif case_group in SPECIAL_CALLS.SCENARIOS:
            entries = {key.partition("#")[0] for key in SPECIAL_CALLS.names(case_group) if key.startswith("forward:")}
            direct.update(key.rsplit(":",1)[1] for key in entries)
            named_extra.update(key.rsplit(":",1)[1] for key in entries if catalog[key][0].endswith(":override"))
    if group in ("vkflat","vxearly","vxlate","vkspecial"):
        for name, source in bridge_sources(bt,api,direct,named_extra).items():
            if name in files:raise ValueError(f"Unexpected duplicate Vulkan bridge file {name}")
            files[name]=source
    return files


def prepare(top, out, group):
    bt=top/"frameworks/libs/binary_translation"
    api=top/"frameworks/libs/native_bridge_support/android_api"
    dst=bt/"android_api/digitalis_extra_proxy"
    files=fixture_sources(bt,api,group)
    hashes=write_sources(dst,files)
    bp=dst/"Android.bp"
    bp.write_text(add_test_module(bp.read_text(),[k for k in files if k.endswith(".cc")],
        headers=("hwvulkan_headers","vulkan_headers","libberberis_guest_loader_headers",
                 "libberberis_guest_os_primitives_headers"),
        generated=(VULKAN_GEN,),
        include_dirs=("frameworks/libs/native_bridge_support/android_api/libvulkan/proxy",
                      "frameworks/libs/native_bridge_support/android_api/libEGL/proxy",
                      "frameworks/libs/native_bridge_support/android_api/libEGL/proxy/include",
                      "frameworks/native/opengl/include"),
        cflags=("-DVK_USE_PLATFORM_ANDROID_KHR",)))
    write_plan(out,case_specs(group),negative_specs(group),hashes,registry=META["registry"])
    print(f"C10 {group}: {len(case_specs(group))} named ordinary Vulkan typed candidates; pending until reviewed.")


if __name__=="__main__":
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("top",type=Path);p.add_argument("manifest",type=Path);p.add_argument("group",choices=GROUPS)
    a=p.parse_args();prepare(a.top,a.manifest,a.group)
