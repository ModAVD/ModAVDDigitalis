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
    "s2-syscall-jump-out": (131, 821, 0, 0, 2999),
    "s2-fault-jump-out": (134, 821, 0, 0, 2999),
    "s2-altered-signature": (134, 820, 0, 0, 0),
    "last-path-permissions": (49, 900, 0, 0, 0),
    "last-path-names": (78, 901, 0, 0, 7630437),
    "last-directory-queries": (61, 901, 0, 0, 4),
    "last-extended-attributes": (7, 901, 0, 0, 0),
    "last-open-flags": (56, 902, 0, 0, 1),
    "last-library-names": (56, 902, 0, 0, 1),
    "last-library-name-short": (56, 900, 0, 0, -13),
    "last-library-name-directory": (56, 900, 0, 0, -2),
    "last-main-image-path": (56, 902, 0, 0, 0),
    "last-cpuinfo": (56, 901, 0, 0, 0),
    "last-positioned-io": (287, 902, 0, 0, 49),
    "last-file-ranges": (47, 902, 0, 0, 90),
    "last-whole-sync": (267, 900, 0, 0, -9),
    "last-device-errors": (64, 900, 0, 0, 1),
    "last-close-forms": (57, 903, 0, 0, 0),
    "last-descriptor-limits": (23, 901, 0, 0, 1),
    "last-memory-files": (279, 903, 0, 0, 0),
    "last-epoll-control": (21, 902, 0, 0, -17),
    "last-epoll-output": (22, 903, 0, 0, 0),
    "last-epoll-null-idle": (22, 900, 0, 0, -14),
    "last-epoll-null-ready": (22, 900, 0, 0, 1),
    "last-readiness": (73, 900, 0, 0, 1),
    "last-counters-and-notices": (19, 902, 0, 0, 5),
    "last-pipe-forms": (59, 905, 0, 0, 97),
    "last-moving-data": (76, 901, 0, 0, 25185),
    "last-fcntl-leases": (25, 902, 0, 0, -22),
    "last-fcntl-queries": (25, 900, 0, 0, 0),
    "last-udp": (206, 900, 0, 0, 6),
    "last-tcp": (202, 903, 0, 0, 1),
    "last-datagram-pair": (212, 901, 0, 0, 0),
    "last-stream-pair": (209, 901, 0, 0, 1),
    "last-clone-flags": (220, 900, 0, 0, 15872),
    "last-clone-refused": (220, 900, 0, 0, 1),
    "last-clone-thread-refused": (220, 900, 0, 0, 1),
    "last-clone-shared-memory": (220, 901, 0, 0, 14080),
    "last-clone-same-stack": (220, 901, 0, 0, 13312),
    "last-clone-link": (220, 900, 0, 0, 0),
    "last-clone-null-parent-tid": (220, 900, 0, 0, -22),
    "last-fork-with-threads": (220, 900, 0, 0, 14848),
    "last-clone3-processes": (435, 900, 0, 0, 10752),
    "last-child-control": (261, 902, 0, 0, 65),
    "last-orphan": (173, 900, 0, 0, 59),
    "last-child-accounting": (153, 900, 0, 0, 0),
    "last-ptrace-memory": (117, 905, 0, 0, 17664),
    "last-ptrace-registers": (117, 900, 0, 0, -22),
    "last-identity-queries": (148, 900, 0, 0, 0),
    "last-limit-queries": (164, 901, 0, 0, 13312),
    "last-scheduler-queries": (125, 900, 0, 0, 0),
    "last-getcpu": (168, 906, 0, 0, 0),
    "last-clock-forms": (114, 900, 0, 0, 0),
    "last-clock-bad-output": (113, 900, 0, 0, 0),
    "last-sleeps": (101, 901, 0, 0, 0),
    "last-timers": (110, 901, 0, 0, -11),
    "last-interval-timers": (103, 901, 0, 0, 0),
    "last-timer-descriptors": (87, 901, 0, 0, 0),
    "last-signal-permissions": (129, 901, 0, 0, 0),
    "last-robust-list": (100, 901, 0, 0, 0),
    "last-futex-bad-pointer": (98, 900, 0, 0, -11),
    "last-seccomp-queries": (277, 901, 0, 0, 0),
    "last-sigaction-forms": (134, 900, 0, 0, 0),
    "last-sigaction-bad-new": (134, 900, 0, 0, 0),
    "last-sigaction-bad-old": (134, 900, 0, 0, 0),
    "last-abort-handler": (134, 901, 0, 0, 0),
    "last-abort-ignored": (134, 900, 0, 0, 6),
    "last-abort-from-thread": (131, 901, 0, 0, 10),
    "last-abort-from-process": (129, 901, 0, 0, 10),
    "last-abort-blocked": (134, 902, 0, 0, 6),
    "last-siginfo-without-handler": (134, 901, 0, 0, 1),
    "last-signal-restorers": (134, 901, 0, 0, 1),
    "last-counting-restorer": (134, 901, 0, 0, 0),
    "last-explicit-return": (139, 900, 0, 0, 10),
    "last-context-stack-pointer": (139, 900, 0, 0, 32),
    "last-context-frame-chain": (139, 900, 0, 0, 0),
    "last-context-bad-magic": (139, 900, 0, 0, 12),
    "last-terminate-self": (129, 900, 0, 0, -22),
    "last-signal-bad-masks": (135, 900, 0, 0, 0),
    "last-signal-queue": (138, 903, 0, 0, 23),
    "last-two-signals": (133, 901, 0, 0, 10),
    "last-altstack-size": (132, 901, 0, 0, -12),
    "last-altstack-autodisarm": (132, 901, 0, 0, 0),
    "last-altstack-bad-new": (132, 900, 0, 0, 0),
    "last-altstack-bad-old": (132, 900, 0, 0, 0),
    "last-break": (214, 900, 0, 0, 0),
    "last-advice": (233, 901, 0, 0, 0),
    "last-locked-pages": (228, 901, 0, 0, 0),
    "last-mapping-forms": (222, 900, 0, 0, 1),
    "last-protection-forms": (226, 900, 0, 0, 0),
    "last-high-half": (222, 901, 0, 0, -22),
    "last-executable-pages": (226, 902, 0, 0, 41),
    "last-maps-descriptor": (80, 901, 0, 0, 33184),
    "last-membarrier": (283, 900, 0, 0, 0),
    "last-patch-while-running": (222, 902, 0, 0, 33),
    "last-exec-environment": (221, 914, 0, 0, 0),
    "last-exec-bad-pointers": (221, 900, 0, 0, -2),
    "last-exec-bad-environment": (221, 900, 0, 0, -2),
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
