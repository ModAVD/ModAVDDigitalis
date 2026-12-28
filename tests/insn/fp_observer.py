# SPDX-License-Identifier: Apache-2.0
"""Per-process CI-only execution witnesses. No production source, Android module or artifact is patched."""
import mmap
from pathlib import Path
import struct
import tempfile
from sigill_protocol import GuestFault

MAGIC = 0x4650545241434531
MAX_SLOTS = 128
HEADER = struct.Struct("<3Q")
SLOT = struct.Struct("<7Q")
DISARM = 2**64-1


class Mailbox:
    def __init__(self, chunk):
        entries = chunk["entries"]
        if len(entries) > MAX_SLOTS:
            raise ValueError("FP witness table too small for chunk")
        self.tmp = tempfile.NamedTemporaryFile(prefix="fp-tier-", mode="w+b")
        self.tmp.truncate(HEADER.size + SLOT.size*MAX_SLOTS)
        self.mem = mmap.mmap(self.tmp.fileno(), 0)
        HEADER.pack_into(self.mem, 0, MAGIC, len(entries), DISARM)
        for e in entries:
            SLOT.pack_into(self.mem, HEADER.size + SLOT.size*e["index"], e["pc"], e["hot_pc"], 1, 0, 1, 0, 0)

    @property
    def env(self):
        return {"DIGITALIS_INSN_FP_OBSERVER": self.tmp.name}

    def measure(self, worker, entry, blobs, mode, heavy, lite, defined):
        index = entry["index"]
        offset = HEADER.size+SLOT.size*index
        result, paths = bytearray(), []
        for blob in blobs:
            # Warm-up results are not observations. One request, one architectural
            # result, one reset of this exact slot, no inferred per-case tier.
            struct.pack_into("<5Q", self.mem, offset+16, 1, 0, 1, 0, 0)
            struct.pack_into("<Q", self.mem, 16, index)
            try:
                try:
                    result.extend(worker.ask(index, [blob]))
                except GuestFault as fault:
                    fault.sample = len(paths)
                    raise
                _, _, la, lb, ha, hb, interp = SLOT.unpack_from(self.mem, offset)
            finally:
                struct.pack_into("<Q", self.mem, 16, DISARM)
            entered_lite, entered_heavy = la == lb, ha == hb
            if interp > 1 or (not interp and entered_lite == entered_heavy):
                raise OSError(f"{entry['key']}: ambiguous/missing FP path sample {len(paths)}: "
                              f"lite={entered_lite}, heavy={entered_heavy}, interpret={interp}")
            if entered_heavy and mode != "two-gear":
                raise OSError("unexpected executed heavy region outside two-gear")
            if mode == "interpret-only" and (entered_heavy or entered_lite or interp != 1):
                raise OSError("interpret-only did not interpret the exact tested instruction")
            wants_lite = mode == "lite-translate-or-interpret" or (mode == "two-gear" and not heavy)
            if wants_lite and defined and lite and not entered_lite:
                raise OSError("installed lite entry not executed by this formal input")
            if mode == "two-gear" and defined and heavy and not entered_heavy:
                raise OSError("installed heavy entry not executed by this formal input")
            if entered_heavy and entered_lite:
                raise OSError("both tiers ran in one single backward-dispatched formal input")
            path = "heavy" if entered_heavy else "lite" if entered_lite else "interpreter"
            if interp and path != "interpreter":
                path += "->interpreter"
            paths.append(path)
        # Force the central NaN-side-exit check to be an observed, oracle-compared
        # finite + exceptional pair, not just evidence that the region was compiled.
        if entry["key"] == "1e224820" and mode == "two-gear":
            # Bind the branch to the bits of the same formal input, not simply two
            # path names seen somewhere in the category. This sentinel is FMAX S0,S1,S2.
            from oracle import LAYOUT
            def values(blob):
                return [struct.unpack_from("<I",blob,LAYOUT[r])[0] for r in ("V1","V2")]
            def nan(v):
                return (v & 0x7f800000) == 0x7f800000 and v & 0x007fffff != 0
            direct = any(path == "heavy" and all((v & 0x7f800000) != 0x7f800000 for v in values(b))
                         for b,path in zip(blobs,paths))
            quiet = any(path == "heavy->interpreter" and any(nan(v) and v & 0x00400000 for v in values(b))
                        for b,path in zip(blobs,paths))
            signaling = any(path == "heavy->interpreter" and any(nan(v) and not v & 0x00400000 for v in values(b))
                            for b,path in zip(blobs,paths))
            if not (direct and quiet and signaling):
                raise OSError(f"FMAX witness missing a finite heavy result or a NaN side exit: {set(paths)}")
        codes = {"heavy":"H", "lite":"L", "interpreter":"I", "heavy->interpreter":"h", "lite->interpreter":"l"}
        return bytes(result), "".join(codes[path] for path in paths)

    def close(self):
        self.mem.close()
        self.tmp.close()


def prepare(bt):
    """Select separate instrumented compilation units *only* for Soong's linux_glibc target."""
    header = Path(__file__).with_name("fp-observer.h").read_text()
    units = (
        ("cpu_emulation/interpreter", "libberberis_interpreter_arm64", "arm64/interpreter-main.cc",
         "uint8_t insn_len = decoder.Decode(ToHostAddr<const uint16_t>(pc));",
         "fp_observer::Interpreted(pc);\n    uint8_t insn_len = decoder.Decode(ToHostAddr<const uint16_t>(pc));", 2),
        ("cpu_emulation/lite_translator", "libberberis_lite_translator_arm64_to_x86_64",
         "arm64_to_x86_64/lite_translate_region.cc", "LiteTranslator translator(machine_code, start_pc, params);",
         "fp_observer::RegionEntry(machine_code, start_pc, false);\n  LiteTranslator translator(machine_code, start_pc, params);", 1),
        ("cpu_emulation/heavy_optimizer/arm64", "libberberis_heavy_optimizer_arm64",
         "heavy_optimize_region.cc", "x86_64::GenCode(&machine_ir, machine_code);",
         "fp_observer::RegionEntry(machine_code, pc, true);\n  x86_64::GenCode(&machine_ir, machine_code);", 1),
    )
    for base, module, filename, before, after, count in units:
        directory = bt/base
        source = directory/filename
        special = source.with_name("fp-observer-"+source.name)
        alternate = special.relative_to(directory).as_posix()
        contents = source.read_text()
        if contents.count(before) != count or special.exists():
            raise ValueError(f"{module}: host observer anchor changed")
        special.write_text(header.replace("#pragma once", "")+"\n"+contents.replace(before,after))
        bp = directory/"Android.bp"
        original = bp.read_text()
        anchor = f'    name: "{module}",'
        if original.count(anchor) != 1:
            raise ValueError(f"{module}: ambiguous Soong observer anchor")
        body = original.split(anchor,1)[1].split("\n}",1)[0]
        if "    target: {" in body or f'"{filename}"' not in body:
            raise ValueError(f"{module}: inspect changed source-selection structure")
        stanza = (f'\n    target: {{\n        linux_glibc: {{\n'
                  f'            exclude_srcs: ["{filename}"],\n            srcs: ["{alternate}"],\n'
                  '        },\n    },')
        bp.write_text(original.replace(anchor,anchor+stanza))
