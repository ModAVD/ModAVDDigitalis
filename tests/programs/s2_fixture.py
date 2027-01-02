# SPDX-License-Identifier: Apache-2.0
"""Host side of the s2- cases: their files and what the host itself knows."""
import argparse
import os
from pathlib import Path
import struct

EHDR = struct.Struct("<16sHHIQQQIHHHHHH")
PHDR = struct.Struct("<IIQQQQQQ")
PT_LOAD, PF_W, ET_DYN, EM_AARCH64 = 1, 2, 3, 183
PAGE_CASES = ("s2-self-maps-flags", "s2-elf-file-map", "s2-elf-container-map",
              "s2-fault-jump-out")
JUMP_CASES = ("s2-handler-jump-out", "s2-syscall-jump-out", "s2-fault-jump-out")
# Bytes of the segment in the file, what they are, and what the file has behind.
SEGMENT, INSIDE, BEHIND = 0x200, 0x5a, 0xe7


def program_headers(data):
    head = EHDR.unpack_from(data)
    if head[0][:6] != b"\x7fELF\x02\x01" or head[2] != EM_AARCH64 or head[9] != PHDR.size:
        raise ValueError("not a little-endian AArch64 ELF")
    return [(head[5] + i * PHDR.size, PHDR.unpack_from(data, head[5] + i * PHDR.size))
            for i in range(head[10])]


def zero_filesz_segment(data):
    """The writable PT_LOAD without file bytes: header offset and fields."""
    found = [(at, p) for at, p in program_headers(data)
             if p[0] == PT_LOAD and p[1] & PF_W and p[5] == 0 and p[6] > 0]
    if len(found) != 1:
        raise ValueError(f"expected one writable PT_LOAD without file bytes, found {len(found)}")
    return found[0]


def place_zero_filesz(data):
    """Put its unused file offset behind the end of the file, as ld did at first.

    There is nothing to read there, so Linux does not look at the offset. It
    keeps the same place within a page as the address.
    """
    at, (kind, flags, _, vaddr, paddr, filesz, memsz, align) = zero_filesz_segment(data)
    offset = (len(data) // align + 1) * align + vaddr % align
    out = bytearray(data)
    PHDR.pack_into(out, at, kind, flags, offset, vaddr, paddr, filesz, memsz, align)
    check_zero_filesz(bytes(out))
    return bytes(out)


def check_zero_filesz(data):
    _, segment = zero_filesz_segment(data)
    if segment[2] <= len(data) or (segment[2] - segment[3]) % segment[7]:
        raise ValueError("the empty segment has to start behind the end of the file")


def program(group, probe):
    """The program that a case runs."""
    if group != "s2-zero-filesz-elf":
        return probe
    path = probe.with_name(probe.name + ".zero-filesz")
    check_zero_filesz(path.read_bytes())
    return path


def shared_object(page):
    """An ELF header page, then a page that is the end of a writable segment.

    The segment goes on in memory with zeros, but the file has other bytes there.
    """
    head = EHDR.pack(b"\x7fELF\x02\x01\x01".ljust(16, b"\0"), ET_DYN, EM_AARCH64, 1, 0,
                     EHDR.size, 0, 0, EHDR.size, PHDR.size, 1, 0, 0, 0)
    segment = PHDR.pack(PT_LOAD, 4 | PF_W, page, page, page, SEGMENT, page + 0x100, page)
    return ((head + segment).ljust(page, b"\0") + bytes([INSIDE]) * SEGMENT).ljust(2 * page, bytes([BEHIND]))


def prepare(work, group, oracle, probe, stat_oracle):
    """Called for the normal run and for the native run with a wrong input."""
    page = os.sysconf("SC_PAGESIZE")
    if group in PAGE_CASES:
        (work / "host-pagesize").write_bytes(struct.pack("<Q", page))
    if group == "s2-elf-file-map":
        (work / "s2-elf").write_bytes(shared_object(page))
    if group == "s2-elf-container-map":
        # Not an ELF itself, like an archive with an uncompressed library.
        (work / "s2-elf").write_bytes(b"container".ljust(4 * page, b"\1") + shared_object(page))
    if group in JUMP_CASES:
        oracle["host-pid-fixture"] = True
        # The usual size on the hosted runners, so that a leak of the stack ends
        # in the same place even if their default changes.
        oracle["s2-stack-bytes"] = 16 << 20
    if group == "s2-main-exits-last-thread":
        # The optimizer thread of two-gear mode goes away after a second without
        # work. If it were there, it would be the last thread instead, depending
        # on how fast the machine is.
        oracle["s2-env"] = {"BERBERIS_OPTIMIZER_THREAD": "0"}
    if group == "s2-self-exe-stat":
        oracle["stat"]["probe"] = stat_oracle(probe)


def receipt(work, group):
    """What a case left in its directory, also when it did not finish."""
    try:
        if group in JUMP_CASES:
            return {"started_jumps": struct.unpack("<Q", (work / "s2-jump-round").read_bytes())[0]}
        if group == "s2-altered-signature":
            words = struct.unpack("<6Q", (work / "s2-signature").read_bytes())
            out = dict(zip(("declared", "pointer", "signed", "altered", "result", "traps"), words))
            return dict(out, outcome=signature_outcome(out), judged=bool(out["declared"]))
    except (OSError, struct.error) as error:
        return {"error": str(error)}
    return None


def signature_outcome(values):
    if values["traps"] & 4:
        return "SIGILL"
    return "accepted" if values["result"] == values["pointer"] else "another pointer"


def accepts_unaltered(values):
    """The same judgement on a signature that nobody altered."""
    return (isinstance(values, dict) and values.get("altered") == values.get("signed") is not None and
            values.get("outcome") == "accepted")


def signature_errors(values, native):
    """Judge the altered signature only where the processor declares signatures.

    Digitalis does not declare them, so what it does is written down and is
    neither right nor wrong. Physical ARM has to declare and to refuse.
    """
    if not isinstance(values, dict) or "outcome" not in values:
        return [f"no receipt of the altered signature: {values}"]
    if not values["declared"]:
        return ["the reference processor declares no pointer signatures"] if native else []
    if values["traps"] & 1:
        return ["signing is declared but not defined"]
    if values["altered"] ^ values["signed"] != 1 << 54:
        return ["the signature was not altered in bit 54"]
    if values["outcome"] == "accepted":
        return ["an altered signature was accepted"]
    return []


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    command = commands.add_parser("zero-filesz", help="finish the program of s2_zero_filesz.c")
    command.add_argument("path", type=Path)
    args = parser.parse_args()
    args.path.write_bytes(place_zero_filesz(args.path.read_bytes()))


if __name__ == "__main__":
    main()
