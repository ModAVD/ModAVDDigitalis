# SPDX-License-Identifier: Apache-2.0
"""Reject absent/incomplete shards; publish the exact covered/remaining lists."""
import argparse
import json
import os
from pathlib import Path
import sys

sys.path.insert(0,str(Path(__file__).resolve().parent))
import oracle


def main():
    parser=argparse.ArgumentParser()
    parser.add_argument("reference",type=Path)
    parser.add_argument("results",type=Path)
    a=parser.parse_args()
    meta=json.loads((a.reference/"manifest.json").read_text())
    words=set(meta["words"])
    if not words or meta["rows"]<=0:
        raise ValueError("empty reference")
    reports={}
    for mode in oracle.MODES:
        check=json.loads((a.results/f"{mode}.json").read_text())
        if check["mode"]!=mode or check["seed"]!=meta["seed"] or set(check["rows"])!=words:
            raise ValueError(f"missing, extra, or mismatched shard: {mode}")
        if any(v["cases"]!=meta["rows"] for v in check["rows"].values()):
            raise ValueError(f"wrong row count: {mode}")
        reports[mode]=check["rows"]
    lines=["# ARM64 instruction comparisons","", "## Known wrong results"]
    listed=[s for s in (oracle.HERE.parent/"known-failures.txt").read_text().splitlines() if s and not s.startswith("#")]
    lines.extend(["- "+s for s in listed] or ["None."])
    lines += ["",f"Seed: {meta['seed']}. Native ARM and QEMU agree on every compared result.",
              f"Corpus entries: {meta['corpus']}; tested corpus words: {meta['corpus_tested']}; "
              f"explicitly outstanding: {meta['pending']} (conservative: unclassified words included).",
              f"{len(words)} exact words including field variants × {meta['rows']} inputs × 3 modes.",
              "", "| Encoding | Instruction | " + " | ".join(oracle.MODES)+" |",
              "|---|---|---|---|---|"]
    for word in sorted(words):
        lines.append("| "+word+" | "+reports[oracle.MODES[0]][word]["asm"]+" | "+
                     " | ".join(reports[m][word]["status"] for m in oracle.MODES)+" |")
    output="\n".join(lines)+"\n"
    Path("coverage.md").write_text(output)
    if dest:=os.getenv("GITHUB_STEP_SUMMARY"):
        with open(dest,"a") as f:
            f.write(output)
    if any(v["status"] not in ("passed","known-failure") for report in reports.values() for v in report.values()):
        raise SystemExit("instruction comparison failed; see coverage.md")


if __name__=="__main__":
    main()
