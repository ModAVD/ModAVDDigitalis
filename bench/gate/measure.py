#!/usr/bin/env python3
"""Time the workloads under several builds of the Linux runner, interleaved, one process per sample.

measure.py GUESTS OUT.jsonl NAME=RUNNER_ROOT... [--rounds N] [--groups game,cpu,real,cold,mc,frame]
Every line of OUT is one round of one workload: {"k": workload, "t": {name: nanoseconds or the like, lower is better}}.
"""
import argparse
import json
import os
from pathlib import Path
import random
import subprocess
import sys

GAME = "virtual list scalar_f32 physics matrix skin dict copy refcount vm sort lz audio f64 blend".split()
REAL = "deflate inflate sqlite sha256 md5 aes curve crc libm qsort text string alloc jobs".split()
CPU = "hdr alpha rgb565 fp32 fma integer".split()
# The contended ones (shared counters, spin lock on two threads) swing by up to 25 % on these machines.
MC = [(s, 1) for s in "caxrlfgs"] + [(s, 2) for s in "caxrfg"]


def parse_best(text):
    """<name> <best ns> <median ns> <checksum>"""
    name, best, _, checksum = text.split()
    return {name: int(best)}, checksum


def parse_cpu(text):
    rows = [list(map(int, line.split())) for line in text.splitlines()]
    assert len(rows) == 30, text
    # Trials 10 to 29 run optimized code. Every input seed appears twice in them.
    return {n: sorted(r[i] for r in rows[10:])[5] for i, n in enumerate(CPU, 1)}, str([r[7:] for r in rows])


def parse_mc(text):
    scenario, threads, per_ms, _ = text.split()
    return {scenario + threads: 1e9 / max(int(per_ms), 1)}, ""


def parse_frame(text):
    median, _, checksum = text.split()
    return {"cold-cache": float(median)}, checksum


def tasks(groups, trials):
    table = {
        "game": [(["game", trials, k], parse_best) for k in GAME],
        # "jobs" measures the scheduler. The others need more trials, until the optimizer thread is done.
        "real": [(["real", 4 * trials, k], parse_best) for k in REAL if k != "jobs"],
        "cold": [(["real", 1, k], parse_best) for k in REAL if k != "jobs"],
        "cpu": [(["cpu"], parse_cpu)],
        "mc": [(["mc", s, n, 100], parse_mc) for s, n in MC],
        "frame": [(["frame", 3000, 0, 0, 20000], parse_frame)],
    }
    return [(g, command, parse) for g in groups for command, parse in table[g]]


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("guests", type=Path)
    p.add_argument("out", type=Path)
    p.add_argument("variants", nargs="+", metavar="NAME=ROOT")
    p.add_argument("--rounds", type=int, default=15)
    p.add_argument("--trials", type=int, default=3)
    p.add_argument("--groups", default="game,cpu,real,cold,mc,frame")
    a = p.parse_args()
    roots = {n: Path(r).resolve() for n, r in (v.split("=", 1) for v in a.variants)}
    guests = a.guests.resolve()
    clean = {k: v for k, v in os.environ.items() if not k.startswith("BERBERIS_") and k != "LD_LIBRARY_PATH"}
    checksums, bad = {}, 0
    with a.out.open("w") as out:
        for r in range(a.rounds):
            cold = {}
            for group, command, parse in tasks(a.groups.split(","), a.trials):
                times = {}
                for name in random.sample(list(roots), len(roots)):
                    root = roots[name]
                    text = subprocess.run([root / "bin/berberis_program_runner_arm64", guests / command[0], *map(str, command[1:])],
                                          env=clean | {"LD_LIBRARY_PATH": str(root / "lib64")}, check=True, timeout=120,
                                          stdout=subprocess.PIPE, text=True).stdout
                    values, checksum = parse(text)
                    for k, v in values.items():
                        times.setdefault(f"{group}/{k}", {})[name] = v
                    key = (group, *command[1:])
                    if checksums.setdefault(key, checksum) != checksum:
                        bad += 1
                        print(f"::error::{key}: {name} computes {checksum}, not {checksums[key]}", file=sys.stderr)
                if group == "cold":
                    # One run of 20 ms says little, the sum of all does.
                    for t in times.values():
                        for name, v in t.items():
                            cold[name] = cold.get(name, 0) + v
                    continue
                for k, t in times.items():
                    out.write(json.dumps({"r": r, "k": k, "t": t}) + "\n")
            if cold:
                out.write(json.dumps({"r": r, "k": "cold/total", "t": cold}) + "\n")
            out.flush()
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
