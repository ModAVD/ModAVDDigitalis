"""Reconstruct the captured assembly from the saved plan and original seeds."""

import json
import runpy
import sys
from pathlib import Path

old = Path(sys.argv[1])
plan = json.loads((old / "data/plan.json").read_text())
make_inputs = runpy.run_path(str(old / "tools/inputs.py"))["make_inputs"]
body = [".text", ".global _start", ".p2align 4", "_start:", "sub sp, sp, #5, lsl #12"]
blobs = []
offset = 0
for kind, bits, n in [
    ("int", 64, 1024),
    ("typical", 32, 1024),
    ("typical", 64, 1024),
    ("special", 32, 256),
    ("special", 64, 256),
]:
    label = kind + str(bits)
    data = make_inputs(kind, bits, n)
    assert len(data) == n * 48
    blobs.append(
        ".p2align 4\n"
        + label
        + ":\n"
        + "".join(
            ".byte " + ",".join(map(str, data[i : i + 32])) + "\n" for i in range(0, len(data), 32)
        )
    )
    for block in [o for o in plan if o["kind"] == kind and o["bits"] == bits]:
        group, op, modes = block["group"], block["op"], block["modes"]
        assert block["start"] == offset and block["n"] == n
        offset += n * modes
        body += [
            "mov w21,#0",
            "1:",
            "lsl x14, x21, #22",
            "msr fpcr,x14",
            "adr x19," + label,
            f"mov x20,#{n}",
            "mov x22,sp",
            "2:",
            "msr fpsr,xzr",
        ]
        if kind == "int" and group == "scalar":
            body += [
                "ldp x6,x7,[x19]",
                "ldr x8,[x19,#16]",
                "msr nzcv,x8",
                op,
                "mrs x10,nzcv",
                "stp x9,x10,[x22]",
            ]
        else:
            body += ["ldp q0,q1,[x19]", "ldr q2,[x19,#32]", op, "str q2,[x22]"]
        body += [
            "mrs x11,fpsr",
            "str w11,[x22,#16]",
            "add x19,x19,#48",
            "add x22,x22,#20",
            "subs x20,x20,#1",
            "b.ne 2b",
            "mov x1,sp",
            f"mov x2,#{20 * n}",
            "bl emit",
            "add w21,w21,#1",
            f"cmp w21,#{modes}",
            "b.ne 1b",
        ]
assert offset == 768000
body += [
    "mov x0,#0",
    "b done",
    "emit:",
    "mov x0,#1",
    "mov x8,#64",
    "svc #0",
    "cmn x0,#4",
    "b.eq emit",
    "cmp x0,#0",
    "b.le failed",
    "add x1,x1,x0",
    "subs x2,x2,x0",
    "b.ne emit",
    "ret",
    "failed:",
    "mov x0,#2",
    "done:",
    "mov x8,#93",
    "svc #0",
] + blobs
Path("suite.S").write_text("\n".join(body) + "\n")
