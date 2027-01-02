"""Break down the fixed 768,000-record run without weighting repeated cold boots."""

import json
from collections import Counter

from . import check
from .stream import decompress

PLAN_SHA = "bf53a7bc17eabe89fbacc392502990da2204260f58bc067256eccd826a22087e"
DETAIL_FIELDS = [
    "component",
    "legs",
    "first_record",
    "input",
    "group",
    "bits",
    "instruction",
    "opcode",
    "n",
    "bits_match",
    "strict_match",
    "only_fpsr_diff",
    "bits_diff",
]
FLAG_FIELDS = ["component", "legs", "input", "opcode", "actual_fpsr", "reference_fpsr", "count"]
CHANGE_FIELDS = [
    "opcode",
    "total",
    "changed",
    "bits_gained",
    "bits_lost",
    "strict_gained",
    "strict_lost",
    "strict_net",
    "flags_only_gained",
    "remaining_bits_diff",
    "remaining_only_fpsr_diff",
]


def blocks():
    plan = json.loads((check.DATA / "plan.json").read_bytes())
    # Match the original v1 kit's digest regardless of whitespace in the checkout.
    if check.sha(json.dumps(plan, indent=1).encode("ascii")) != PLAN_SHA:
        raise ValueError("The instruction plan changed")
    for block in plan:
        start = block["start"]
        end = start + block["n"] * block["modes"]
        op = block["op"].split()[0].upper()
        yield block, op, start, end


def count(data, reference, start, end, flags, kind, op):
    matched = exact = 0
    for i in range(20 * start, 20 * end, 20):
        if data[i : i + 20] == reference[i : i + 20]:
            matched += 1
            exact += 1
        elif data[i : i + 16] == reference[i : i + 16]:
            matched += 1
            actual = int.from_bytes(data[i + 16 : i + 20], "little")
            expected = int.from_bytes(reference[i + 16 : i + 20], "little")
            flags[(kind, op, actual, expected)] += 1
    return matched, exact


def transitions(old, new, reference):
    """Count the cases crossing the reference in each direction, including cancellations."""
    result = {}
    for _, op, start, end in blocks():
        stats = result.setdefault(op, Counter())
        stats["total"] += end - start
        for i in range(20 * start, 20 * end, 20):
            prev, cur, ref = old[i : i + 20], new[i : i + 20], reference[i : i + 20]
            current_bits = cur[:16] == ref[:16]
            if not current_bits:
                stats["remaining_bits_diff"] += 1
            elif cur != ref:
                stats["remaining_only_fpsr_diff"] += 1
            if prev == cur:
                continue
            stats["changed"] += 1
            was_correct = prev[:16] == ref[:16]
            if current_bits != was_correct:
                stats["bits_gained" if current_bits else "bits_lost"] += 1
            if cur == ref:
                stats["strict_gained"] += 1
                if was_correct:
                    stats["flags_only_gained"] += 1
            elif prev == ref:
                stats["strict_lost"] += 1
    changes = []
    for op, stats in result.items():
        stats["strict_net"] = stats["strict_gained"] - stats["strict_lost"]
        changes.append(dict(opcode=op, **{k: stats[k] for k in CHANGE_FIELDS[1:]}))
    changes.sort(key=lambda r: (-abs(r["strict_net"]), -r["changed"], r["opcode"]))
    return changes


def analyze(raw, rows, before, after):
    reference = check.reference("suite")
    by_digest = {}
    for r in rows:
        if r["id"] == "native":
            continue
        for leg, a in enumerate(r["accuracies"], 1):
            versions = by_digest.setdefault(a["suite"]["sha256"], {})
            versions.setdefault(r["id"], []).append(leg)
    details, flag_rows, pair = [], [], {}
    lookup = {r["id"]: r for r in rows}
    for digest, versions in by_digest.items():
        key = next(iter(versions))
        first = versions[key][0]
        path = raw / f"{first:02d}-{key}.acc.suite.bin.xz"
        data = decompress(path, "suite", check.COUNTS["suite"])
        if len(data) != len(reference) or check.sha(data) != digest:
            raise ValueError("Instruction record changed while verifying")
        detail, flags = [], Counter()
        for b, op, start, end in blocks():
            n = end - start
            bits, exact = count(data, reference, start, end, flags, b["kind"], op)
            instruction = " / ".join(b["op"].splitlines())
            detail.append(
                [
                    start,
                    b["kind"],
                    b["group"],
                    b["bits"],
                    instruction,
                    op,
                    n,
                    bits,
                    exact,
                    bits - exact,
                    n - bits,
                ]
            )
        for version, legs in versions.items():
            row = lookup[version]
            expected = row["accuracies"][legs[0] - 1]["suite"]
            for i, field in enumerate(["total", "value", "exact"], 6):
                if sum(t[i] for t in detail) != expected[field]:
                    raise ValueError("Opcode totals differ from suite totals")
            label = " ".join(f"B{i}" for i in legs)
            details.extend([[version, label, *values] for values in detail])
            if sum(flags.values()) != expected["value"] - expected["exact"]:
                raise ValueError("FPSR breakdown does not match suite totals")
            flag_rows.extend(
                [version, label, kind, op, f"0x{got:08x}", f"0x{ref:08x}", n]
                for (kind, op, got, ref), n in sorted(flags.items())
            )
            if row["reproducible"]:
                row["missing_qc"] = sum(
                    n
                    for (kind, op, got, ref), n in flags.items()
                    if kind == "int" and (got ^ ref) == (1 << 27) and ref & (1 << 27)
                )
            if version in {before["id"], after["id"]} and row["reproducible"]:
                pair[version] = data
    delta = None
    if len(pair) == 2:
        changes = transitions(pair[before["id"]], pair[after["id"]], reference)
        totals = {k: sum(r[k] for r in changes) for k in CHANGE_FIELDS[1:]}
        if (
            totals["total"] != check.COUNTS["suite"]
            or totals["strict_net"] != after["suite"]["exact"] - before["suite"]["exact"]
            or totals["bits_gained"] - totals["bits_lost"]
            != after["suite"]["value"] - before["suite"]["value"]
        ):
            raise ValueError("Transitions disagree with suite totals")
        delta = dict(before=before["id"], after=after["id"], totals=totals, opcodes=changes)
    return details, flag_rows, delta
