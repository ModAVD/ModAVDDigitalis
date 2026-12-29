# SPDX-License-Identifier: Apache-2.0
"""Replay four historical failures only in the negative control's private copy."""
import json
from pathlib import Path
import shutil
import struct

source = Path(__file__).resolve().parent
checker = Path("checker-known-negative")
actual = Path("actual-known-negative")
checker.mkdir()
for name in ("check.py", "features.txt", "syscall-subitems.json", "known-failures.txt", "d13_negative.py",
             "s2_fixture.py"):
    shutil.copyfile(source / name, checker / name)
shutil.copytree("actual", actual)
with (checker / "known-failures.txt").open("a") as known:
    known.write("""
pipe2/10 interpret-only 0 -22 Historical packet-mode error
fcntl/60 interpret-only 0 -38 Historical unsupported OFD lock
fstat/90 interpret-only -14 guest-signal:11@0x1/exit:-11 Historical stat fault
openat/90 interpret-only -14 guest-signal:11@0x1/exit:-11 Historical pathname fault
""")

index = json.loads((actual / "index.json").read_text())


def record(group, nr, case, expected):
    path = actual / (group + ".bin")
    raw = bytearray(path.read_bytes())
    matches = [i for i, row in enumerate(struct.iter_unpack("<IIqII", raw))
               if row == (nr, case, expected, 0, 0)]
    if len(matches) != 1 or index[group]["execution_error"] or index[group]["returncode"] != 37:
        raise ValueError(f"Missing successful input for {group}/{case}")
    return path, raw, 24 * matches[0] + 8


# Leave the passing pipe2 result intact, and substitute a different wrong errno.
record("pipe2-1", 59, 10, 0)
path, raw, offset = record("fcntl-3", 25, 60, 0)
struct.pack_into("<q", raw, offset, -22)
path.write_bytes(raw)

# Both failures have an exit but no returned value. Only the first has a
# complete signal receipt, with the right SVC and X8 but the wrong address.
for group, nr, fault in (("fstat-2", 80, True), ("openat-2", 56, False)):
    path, raw, _ = record(group, nr, 90, -14)
    if len(raw) != 24:
        raise ValueError(f"Expected a single record for {group}")
    path.write_bytes(b"")
    index[group]["returncode"] = -11
    pc = index[group]["svc_site"]
    log = f"Guest signal 11 (fault_addr=0x2, pc={pc:#x}) has no guest handler\n" if fault else ""
    (actual / (group + ".err")).write_text(log + f"x8 ={nr:016x}\n")
(actual / "index.json").write_text(json.dumps(index))
