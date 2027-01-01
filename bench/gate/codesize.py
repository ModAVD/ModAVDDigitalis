#!/usr/bin/env python3
"""Bytes of optimized code per workload, from the translator's own perf map. Exact: without the optimizer thread the
same build always gives the same number.

codesize.py GUESTS OUT.jsonl NAME=RUNNER_ROOT...    (needs a writable /data/local/tmp)
"""
import json
import os
from pathlib import Path
import re
import subprocess
import sys

from measure import GAME, REAL


def main(guests, out, *variants):
    guests = Path(guests).resolve()
    roots = {n: Path(r).resolve() for n, r in (v.split("=", 1) for v in variants)}
    jobs = [("frame/cold-cache", ["frame", 3000, 0, 0, 20000])]
    jobs += [(f"game/{k}", ["game", 3, k]) for k in GAME] + [(f"real/{k}", ["real", 3, k]) for k in REAL if k != "jobs"]
    with open(out, "w") as result:
        for k, command in jobs:
            t = {}
            for name, root in roots.items():
                p = subprocess.Popen([root / "bin/berberis_program_runner_arm64", guests / command[0], *map(str, command[1:])],
                                     stdout=subprocess.DEVNULL,
                                     env=os.environ | {"LD_LIBRARY_PATH": str(root / "lib64"), "BERBERIS_OPTIMIZER_THREAD": "0", "BERBERIS_PROFILING": "1"})
                if p.wait():
                    sys.exit(f"::error::{k} {name}: exit code {p.returncode}")
                log = f"/data/local/tmp/perf-{p.pid}.map"  # created write-only
                text = subprocess.check_output(["sudo", "cat", log], text=True)
                subprocess.run(["sudo", "rm", log], check=True)
                last = {}  # guest address: the code translated for it last
                for m in re.finditer(r"^\S+ 0x([0-9a-f]+) .*_(\w+)_0x([0-9a-f]+)\+\d+$", text, re.M):
                    last[m[3]] = int(m[1], 16) if m[2] == "heavy" else 0
                t[name] = sum(last.values())
            result.write(json.dumps({"k": k, "t": t}) + "\n")
            print(k, t)


if __name__ == "__main__":
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    main(*sys.argv[1:])
