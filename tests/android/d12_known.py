# SPDX-License-Identifier: Apache-2.0
"""Known wrong results of the D12, extra table and interface method cases, in d12-known-wrong.json.

The file has the same form and rules as mock/c10-known-wrong.json: one entry for
one case, with the exact receipt of a CI run, the reason and the link to that
run. A wrong value that has an entry is reported as known wrong and stays
pending. It never counts as tested. Everything else is an error: a wrong value
without an entry, an entry whose case now fails in another way or not at all,
and a case that did not finish. Negative controls cannot have an entry.

A receipt has only what a second run repeats:
  mismatch  the differing words of a host GTest and the places that failed
  signal    the fault that ended the process, and the words it wrote before
  value     the exit code and the output of a program or an app case
  failure   the messages of the failed assertions of a guest GTest
  crash     what Android reported about an app process that ended
"""
import hashlib
import json
from pathlib import Path
import re
import signal
import sys

HERE = Path(__file__).resolve().parent
KNOWN = HERE / "d12-known-wrong.json"
EVIDENCE = re.compile(r"https://github\.com/ModAVD/ModAVDDigitalis/actions/runs/[1-9][0-9]*(?:/job/[1-9][0-9]*)?")
# Faults of the process itself. A timeout, a kill from outside or an
# interruption says nothing about the translator and is always an error.
FAULTS = {"SIGABRT", "SIGBUS", "SIGFPE", "SIGILL", "SIGSEGV", "SIGSYS", "SIGTRAP"}
WORDS = re.compile(r"(?:[0-9a-f]{1,16},)+")
PLACE = re.compile(r"[A-Za-z0-9_.-]+:[1-9][0-9]*")
ACCEPTED = {"observed", "known-wrong"}


def candidates():
    """Every case that may have an entry."""
    for path in (HERE, HERE / "mock"):
        if str(path) not in sys.path:
            sys.path.insert(0, str(path))
    import d12_env
    import d12_oracle
    import d12_program
    import extra_forwards
    import itf_forwarding
    import remaining_forwarding
    from upstream import d12_ndk
    return (set(d12_env.cases()) | set(extra_forwards.cases()) | set(remaining_forwarding.D12_KEYS)
            | set(itf_forwarding.cases()) | set(d12_oracle.keys())
            | set(d12_program.keys()) | set(d12_ndk.keys()))


def signal_name(number):
    try:
        return signal.Signals(number).name
    except ValueError:
        return f"signal-{number}"


def fault(exit_code):
    """The receipt of a process that a fault ended, or an error for any other end."""
    number = -exit_code if exit_code < 0 else exit_code - 128
    name = signal_name(number)
    if name not in FAULTS:
        raise ValueError(f"the process was ended from outside: {name}")
    return {"kind": "signal", "exit": exit_code, "signal": name, "planned_vectors": 0, "vectors": []}


def read_vectors(raw, tag, key, planned):
    found = {}
    for line in raw.splitlines():
        if not line.startswith(tag + "\t"):
            continue
        cols = line.split("\t")
        if (len(cols) != 5 or cols[1] != key or not re.fullmatch(r"[0-9]+", cols[2])
                or int(cols[2]) in found or int(cols[2]) >= planned
                or not all(WORDS.fullmatch(col) for col in cols[3:])):
            raise ValueError(f"{key}: extra, repeated or malformed vector")
        found[int(cols[2])] = [[int(word, 16) for word in col[:-1].split(",")] for col in cols[3:]]
    if set(found) != set(range(len(found))):
        raise ValueError(f"{key}: an earlier vector is missing")
    return [found[i] for i in range(len(found))]


def differences(vectors):
    rows = []
    for i, (expected, actual) in enumerate(vectors):
        changed = []
        for j in range(max(len(expected), len(actual))):
            want = expected[j] if j < len(expected) else None
            got = actual[j] if j < len(actual) else None
            if want != got:
                changed.append([j, want, got])
        rows.append({"vector": i, "expected_length": len(expected), "actual_length": len(actual),
                     "differences": changed})
    return rows


def host_result(raw, tag, key, test, planned, exit_code):
    """Status and receipt of one host GTest, from its output and its exit code."""
    name = re.escape(test)
    started = len(re.findall(r"^\[\s*RUN\s*\] " + name + r"\s*$", raw, re.M)) == 1
    passed = re.search(r"^\[\s*OK\s*\] " + name + r" \(", raw, re.M) is not None
    failed = re.search(r"^\[\s*FAILED\s*\] " + name + r" \(", raw, re.M) is not None
    vectors = read_vectors(raw, tag, key, planned)
    if type(exit_code) is not int or not started:
        raise ValueError(f"{key}: the test did not run to an end")
    if exit_code < 0 and not passed and not failed:
        return "signal", {**fault(exit_code), "planned_vectors": planned, "vectors": differences(vectors)}
    if (exit_code == 0 and passed and not failed and len(vectors) == planned
            and all(expected == actual for expected, actual in vectors)):
        return "observed", None
    places = [f"{file}:{line}" for file, line in
              re.findall(r"^(?:\S*/)?([^/\s:]+):([0-9]+): Failure\s*$", raw, re.M)]
    if exit_code == 1 and failed and not passed and places:
        return "mismatch", {"kind": "mismatch", "planned_vectors": planned,
                            "vectors": differences(vectors), "failures": places}
    raise ValueError(f"{key}: the values, the GTest result and the exit code {exit_code} do not agree")


def _word(value):
    return type(value) is int and 0 <= value < 1 << 64


def _valid_vectors(rows, planned):
    if type(planned) is not int or not 0 <= planned <= 64 or not isinstance(rows, list) or len(rows) > planned:
        return False
    for i, row in enumerate(rows):
        if (not isinstance(row, dict)
                or set(row) != {"vector", "expected_length", "actual_length", "differences"}
                or type(row["vector"]) is not int or row["vector"] != i
                or not isinstance(row["differences"], list)):
            return False
        want, got = row["expected_length"], row["actual_length"]
        if not all(type(n) is int and 1 <= n <= 65536 for n in (want, got)):
            return False
        last, extra = -1, set()
        for change in row["differences"]:
            if not isinstance(change, list) or len(change) != 3:
                return False
            j, expected, actual = change
            if (type(j) is not int or not last < j < max(want, got) or expected == actual
                    or (not _word(expected) if j < want else expected is not None)
                    or (not _word(actual) if j < got else actual is not None)):
                return False
            if j >= min(want, got):
                extra.add(j)
            last = j
        if extra != set(range(min(want, got), max(want, got))):
            return False
    return True


def _text(value, empty=False):
    return isinstance(value, str) and (empty or bool(value.strip()))


def valid_receipt(receipt):
    if not isinstance(receipt, dict):
        return False
    fields = {"mismatch": {"planned_vectors", "vectors", "failures"},
              "signal": {"planned_vectors", "vectors", "exit", "signal"},
              "value": {"exit", "actual"},
              "failure": {"messages"},
              "crash": {"short", "long"}}.get(receipt.get("kind"))
    if fields is None or set(receipt) != fields | {"kind"}:
        return False
    kind = receipt["kind"]
    if kind in ("mismatch", "signal") and not _valid_vectors(receipt["vectors"], receipt["planned_vectors"]):
        return False
    if kind == "mismatch":
        places = receipt["failures"]
        return (isinstance(places, list) and bool(places)
                and all(isinstance(place, str) and PLACE.fullmatch(place) for place in places))
    if kind == "signal":
        code = receipt["exit"]
        if type(code) is not int or not (code < 0 or 128 < code < 256) or receipt["signal"] not in FAULTS:
            return False
        return signal_name(-code if code < 0 else code - 128) == receipt["signal"]
    if kind == "value":
        return (type(receipt["exit"]) is int and 0 <= receipt["exit"] < 124
                and _text(receipt["actual"], empty=True))
    if kind == "failure":
        messages = receipt["messages"]
        return isinstance(messages, list) and bool(messages) and all(_text(m) for m in messages)
    return _text(receipt["short"]) and _text(receipt["long"], empty=True)


def _no_repeated_fields(pairs):
    result = {}
    for name, value in pairs:
        if name in result:
            raise ValueError(f"Repeated field in the D12 known-wrong file: {name}")
        result[name] = value
    return result


def read_policy(text, keys):
    policy = json.loads(text, object_pairs_hook=_no_repeated_fields)
    if (not isinstance(policy, dict) or set(policy) != {"schema", "entries"}
            or type(policy["schema"]) is not int or policy["schema"] != 1
            or not isinstance(policy["entries"], dict)):
        raise ValueError("Invalid D12 known-wrong file")
    for key, entry in policy["entries"].items():
        if (key not in keys or not isinstance(entry, dict) or set(entry) != {"receipt", "reason", "evidence"}
                or not _text(entry["reason"]) or not isinstance(entry["evidence"], str)
                or not EVIDENCE.fullmatch(entry["evidence"]) or not valid_receipt(entry["receipt"])):
            raise ValueError(f"Invalid D12 known-wrong entry: {key}")
    return policy["entries"]


def load():
    text = KNOWN.read_bytes()
    return read_policy(text.decode("utf-8"), candidates()), hashlib.sha256(text).hexdigest()


def verdict(key, status, receipt, entries):
    """The measured status, or how it compares with the entry for this case."""
    entry = entries.get(key)
    if entry is None:
        return status
    return "known-wrong" if receipt is not None and receipt == entry["receipt"] else "known-wrong-changed"


def describe(key, status, receipt, result, entries):
    """Print a result that is not simply right, with what an entry would need."""
    if result == "observed":
        return
    print(f"{key}: {result} (measured: {status})", flush=True)
    if receipt is not None:
        print("  receipt:", json.dumps(receipt, sort_keys=True), flush=True)
    if result == "known-wrong-changed":
        print("  entry:", json.dumps(entries[key]["receipt"], sort_keys=True), flush=True)
