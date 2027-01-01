#!/usr/bin/env python3
"""Decide whether NEW is more than 5 % slower than BASE on any workload.

judge.py RESULT.jsonl... [--waivers NEW_WAIVER_LINES] [--summary FILE]
One file per machine, each with the variants base, again (the same bytes as base) and new.
For a workload, a machine's figure is the median over the rounds of new/base within a round. What counts is the median of
the machines: one processor model may take a change badly that the others do not notice.
"""
import argparse
from collections import defaultdict
import json
from pathlib import Path
import re
from statistics import median
import sys

LIMIT = 5.0
# frame.c depends on where code lands in the caches: on AMD machines the same build differs from itself by up to 13 %.
REPORT_ONLY = {"frame/cold-cache"}
NOISE = 3.0  # "again" has to stay within this, or the machines were too busy to tell


def waivers(path):
    """<workload> <highest accepted slowdown in %> <issue URL> <reason>"""
    allowed = {}
    for line in path.read_text(encoding="utf-8").splitlines() if path else []:
        if not line.strip() or line.startswith("#"):
            continue
        fields = line.split("\t")
        if len(fields) != 4 or not re.fullmatch(r"\d+(\.\d+)?", fields[1]) or not re.fullmatch(r"https://github\.com/ModAVD/ModAVD/issues/\d+", fields[2]) or not fields[3].strip():
            sys.exit(f"::error::bad waiver, expected workload, percent, issue and reason separated by tabs: {line}")
        allowed[fields[0]] = max(float(fields[1]), allowed.get(fields[0], 0))
    return allowed


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("results", nargs="+", type=Path)
    p.add_argument("--waivers", type=Path)
    p.add_argument("--summary", type=Path)
    p.add_argument("--sizes", type=Path, help="output of codesize.py for base and new")
    p.add_argument("--machines", type=int, default=3)
    p.add_argument("--report-only", action="store_true", help="warn instead of failing")
    a = p.parse_args()
    allowed = waivers(a.waivers)
    rows = defaultdict(lambda: defaultdict(list))
    for f in a.results:
        for line in f.open():
            x = json.loads(line)
            rows[x["k"]][f].append(x["t"])
    sizes = {x["k"]: x["t"] for x in map(json.loads, a.sizes.open())} if a.sizes else {}
    change = lambda rounds, name: 100 * (median(t[name] / t["base"] for t in rounds) - 1)
    lines = ["| workload | new | each machine | base again | optimized code | |", "|---|---:|---|---:|---:|---|"]
    failed = []
    for k, machines in rows.items():
        if len(machines) != a.machines:
            failed.append(k)
            lines.append(f"| {k} | | | | | {len(machines)} machines instead of {a.machines} |")
            continue
        each = [change(r, "new") for r in machines.values()]
        new, again = median(each), median(change(r, "again") for r in machines.values())
        note = ""
        if k in REPORT_ONLY:
            note = "slower, but this one never fails the gate" if new > LIMIT else ""
        elif abs(again) > NOISE:
            note = "too noisy, run it again"
            failed.append(k)
        elif new > LIMIT and new <= allowed.get(k, 0):
            note = f"slower, accepted up to {allowed[k]:g} %"
        elif new > LIMIT:
            note = "**slower than allowed**"
            failed.append(k)
        elif max(each) > LIMIT:
            note = "slower on one machine"
        size = f"{100 * (sizes[k]['new'] / sizes[k]['base'] - 1):+.1f} %" if k in sizes else ""
        lines.append(f"| {k} | {new:+.1f} % | {' '.join(f'{x:+.1f}' for x in each)} | {again:+.1f} % | {size} | {note} |")
    lines += ["", f"Limit: {LIMIT:g} %. " + ("Failed: " + ", ".join(failed) if failed else "Passed.")]
    text = "\n".join(lines) + "\n"
    print(text)
    if a.summary:
        with a.summary.open("a", encoding="utf-8") as out:
            out.write(text)
    if failed or not rows:
        problem = "performance gate: " + (", ".join(failed) or "no results")
        if a.report_only:
            print("::warning::" + problem)
        else:
            sys.exit("::error::" + problem)


if __name__ == "__main__":
    main()
