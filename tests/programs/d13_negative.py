# SPDX-License-Identifier: Apache-2.0
"""Run the same probes with wrong stimuli; evaluate the genuine raw receipt."""

import tempfile
from pathlib import Path

# (actual syscall number, row, thread, round, exact output of the bad stimulus)
CONTROLS = {
    "d13-own-identity": (119, 800, 0, 0, -22),
    # Invalid usage selector leaves the poisoned time fields untouched.
    "d13-usage-layout": (165, 802, 0, 0, 0),
    "d13-clock-signal": (129, 800, 0, 0, -3),
    "d13-local-sockets": (207, 801, 0, 0, 81),
    "d13-file-metadata": (88, 803, 0, 0, 2345),
    "d13-event-flags": (22, 802, 0, 0, 1110),
    "d13-file-events": (29, 801, 0, 0, 3),
    "d13-mapped-data": (222, 802, 0, 0, 62),
    "d13-owned-fds": (285, 801, 0, 0, 4),
    "d13-timer-status": (167, 802, 0, 0, 0),
    "d13-owned-maps": (56, 800, 0, 0, 0),
    "d13-process-events": (260, 801, 0, 0, 6144),
    "d13-messages": (243, 804, 0, 0, 5784129),
    "d13-file-lock-flags": (25, 800, 0, 0, 2),
    "d13-local-flags": (25, 807, 0, 0, 0),
    "d13-process-affinity": (59, 800, 0, 0, 0),
    "d13-private-data-pages": (229, 801, 0, 0, 99),
    "d13-owned-signal-queue": (137, 801, 0, 0, 1340),
    "d13-vfork-exit": (220, 802, 0, 0, 8192),
    "d13-owned-lifecycle": (157, 800, 0, 0, 0),
    "d13-owned-limits": (134, 802, 0, 0, 0),
    "d13-file-content": (437, 801, 0, 0, 2),
    "d13-page-shapes": (216, 801, 0, 0, 193),
    "d13-child-observations": (220, 801, 0, 0, 0),
    "d13-owned-lock-peer": (25, 801, 0, 0, 0),
    "d13-wait-epoll": (22, 801, 0, 0, 12),
    "d13-wait-suspend": (133, 801, 0, 0, 12),
    "d13-plain-path-and-pipe": (25, 805, 0, 0, 81),
    "d13-owned-tls": (220, 800, 0, 0, 9728),
    "d13-child-signal": (129, 801, 0, 0, -1),
    "s2-openat2-flags": (437, 820, 0, 0, 1),
    "s2-prctl-null-filter": (167, 820, 0, 0, -22),
    "s2-self-exe-open": (56, 820, 0, 0, -1000),
    "s2-self-exe-stat": (79, 823, 0, 0, 16384),
    "s2-self-maps-flags": (56, 820, 0, 0, 0),
    "s2-thread-churn": (220, 830, 0, 0, 1996),
    "s2-main-exits": (93, 821, 1, 0, 332833500),
    "s2-main-exits-last-thread": (93, 821, 1, 0, 332833500),
    "s2-worker-exit-group": (94, 821, 1, 0, 332833500),
    "s2-zero-filesz-elf": (222, 820, 0, 0, 182),
    "s2-elf-file-map": (222, 821, 0, 0, 0),
    "s2-elf-container-map": (222, 821, 0, 0, 0),
    "s2-handler-jump-out": (131, 821, 0, 0, 2999),
    "s2-altered-signature": (134, 820, 0, 0, 0),
}


def run_control(args, name, cmd, prepare, ordinary_run, receipt):
    # Fresh fixture directory: a negative control never mutates the positive
    # run's files, file descriptors, handler state, process mask or scheduler.
    with tempfile.TemporaryDirectory(prefix="negative-", dir=args.cwd.resolve()) as tmp:
        work = Path(tmp)
        oracle, lock = prepare(work, name, "native")
        oracle["d13-wrong-stimulus"] = True
        assert lock is None
        with (args.output / (name + ".negative.bin")).open("wb") as out, \
             (args.output / (name + ".negative.err")).open("wb") as err:
            rc, error, _ = ordinary_run([*cmd[:-1], "neg-" + name], work, out, err,
                                        args.timeout, oracle)
        return {"returncode": rc, "error": error, "oracle": oracle, "s2": receipt(work, name)}


def inspect(directory, name, entry, spec, records, transcript, resolve_expected, matches):
    nr, case, thread, rnd, bad = CONTROLS[name]
    key = (name, nr, case, thread, rnd)
    receipt = entry.get("d13_negative", {})
    if receipt.get("returncode") != spec["expected_exit"] or receipt.get("error"):
        return [f"{name}: negative control has no complete independent process exit"]
    try:
        raw, errors = transcript(directory / (name + ".negative.bin"))
        if errors or set((name, *k) for k in raw) != set(spec["rows"]):
            return [f"{name}: incomplete negative-control receipt"]
        observed = raw[(nr, case, thread, rnd)]
        actuals = {(name, *k): v for k, v in raw.items()}
        oracle = receipt["oracle"]
        target = resolve_expected(records[key]["expected"], oracle, oracle, "native", actuals, name)
        if observed != bad or matches(observed, target):
            return [f"{name}: negative stimulus expected {bad}, got {observed}; criterion {target}"]
    except (OSError, KeyError, TypeError, ValueError) as exc:
        return [f"{name}: invalid negative-control evidence: {exc}"]
    return []
