#!/usr/bin/env python3
"""Count the x86-64 instructions each workload executes under several builds of the Linux runner.

count.py GUESTS OUT.jsonl NAME=RUNNER_ROOT... [--repeat N] [--optimizer-thread 0|1]
Valgrind counts them; nothing depends on how busy the machine is, so all cores are used.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import subprocess
import sys

from measure import GAME, REAL


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("guests", type=Path)
    p.add_argument("out", type=Path)
    p.add_argument("variants", nargs="+", metavar="NAME=ROOT")
    p.add_argument("--repeat", type=int, default=1)
    p.add_argument("--trials", type=int, default=2)
    p.add_argument("--optimizer-thread", default="0")
    a = p.parse_args()
    roots = {n: Path(r).resolve() for n, r in (v.split("=", 1) for v in a.variants)}
    guests = a.guests.resolve()
    clean = {k: v for k, v in os.environ.items() if not k.startswith("BERBERIS_") and k != "LD_LIBRARY_PATH"}

    def one(job):
        r, k, command, name = job
        root = roots[name]
        # Translated code is written at run time: smc-check=all.
        run = subprocess.run(["valgrind", "--tool=cachegrind", "--cache-sim=no", "--cachegrind-out-file=/dev/null", "--smc-check=all",
                              root / "bin/berberis_program_runner_arm64", guests / command[0], *map(str, command[1:])],
                             env=clean | {"LD_LIBRARY_PATH": str(root / "lib64"), "BERBERIS_OPTIMIZER_THREAD": a.optimizer_thread},
                             capture_output=True, text=True, timeout=900)
        found = re.search(r"I\s+refs:\s+([\d,]+)", run.stderr)
        if run.returncode or not found:
            return job, None, run.stdout[-300:] + run.stderr[-600:]
        return job, int(found[1].replace(",", "")), run.stdout

    jobs = [(r, f"{g}/{k}", (g, a.trials, k), n) for r in range(a.repeat) for g, ks in (("game", GAME), ("real", REAL)) for k in ks for n in roots]
    rows, failed = {}, 0
    with ThreadPoolExecutor(os.cpu_count()) as pool:
        for (r, k, _, name), count, text in pool.map(one, jobs):
            if count is None:
                failed += 1
                print(f"::error::{k} {name}: {text}", file=sys.stderr)
            else:
                rows.setdefault((r, k), {})[name] = count
    with a.out.open("w") as out:
        for (r, k), t in rows.items():
            out.write(json.dumps({"r": r, "k": k, "t": t}) + "\n")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
