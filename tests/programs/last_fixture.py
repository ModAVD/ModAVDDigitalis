# SPDX-License-Identifier: Apache-2.0
"""Files, and values of this machine, for the last_*_cases.h programs."""
import errno
import mmap
import os
from pathlib import Path
import resource
import struct
import time

ALARM_CLOCKS = {8: time.CLOCK_REALTIME, 9: 7}  # CLOCK_BOOTTIME has no name on every Python.


def result(call):
    """What the kernel returns for this call: a value or a negative error."""
    try:
        return call()
    except OSError as error:
        return -error.errno


def signed(value):
    return value - (1 << 64) if value >= 1 << 63 else value


def online_nodes(path=Path("/sys/devices/system/node/online")):
    nodes = set()
    for part in path.read_text().strip().split(","):
        first, _, last = part.partition("-")
        nodes.update(range(int(first), int(last or first) + 1))
    return sorted(nodes)


def direct_io(work):
    """The same unaligned requests, made here, on a file of the same directory."""
    file = work / "direct-reference"
    file.write_bytes(bytes(8192))
    buffer = mmap.mmap(-1, 4096)
    fd = os.open(file, os.O_RDWR | os.O_DIRECT)
    try:
        with memoryview(buffer) as view:
            return {"last-direct-read-offset": result(lambda: os.preadv(fd, [view], 1)),
                    "last-direct-read-length": result(lambda: os.preadv(fd, [view[:100]], 0)),
                    "last-direct-write-offset": result(lambda: os.pwritev(fd, [view], 1)),
                    "last-direct-write-length": result(lambda: os.pwritev(fd, [view[:100]], 0))}
    finally:
        os.close(fd)


def swap_total():
    for line in Path("/proc/meminfo").read_text().splitlines():
        if line.startswith("SwapTotal:"):
            return int(line.split()[1]) * 1024
    raise ValueError("No SwapTotal in /proc/meminfo")


def alarm_clock(clock):
    """Zero, or the error on a machine that has no clock to wake it."""
    try:
        time.clock_gettime(clock)
    except OSError as error:
        return -error.errno
    return 0


def prepare(work, group, oracle, probe, stat_oracle):
    values = oracle["values"]
    (work / "host-pagesize").write_bytes(struct.pack("<Q", os.sysconf("SC_PAGESIZE")))
    if group == "last-main-image-path":
        oracle["stat"]["probe"] = stat_oracle(probe)
    elif group == "last-cpuinfo":
        values["last-processors"] = sum(
            line.startswith("processor") for line in Path("/proc/cpuinfo").read_text().splitlines())
    elif group == "last-file-ranges":
        fd = os.open(work / "fixture", os.O_RDONLY)
        try:
            values["last-fadvise-negative-offset"] = result(
                lambda: os.posix_fadvise(fd, -4096, 0, os.POSIX_FADV_NORMAL) or 0)
        finally:
            os.close(fd)
    elif group == "last-whole-sync":
        os.sync()
    elif group == "last-device-errors":
        (work / "direct").write_bytes(b"A" * 4096 + b"M" * 4096)
        values.update(direct_io(work))
    elif group == "last-identity-queries":
        values["last-nodename"] = signed(int.from_bytes(os.uname().nodename.encode()[:8], "little"))
        values["last-swap-total"] = swap_total()
    elif group == "last-limit-queries":
        for name, which in (("as", resource.RLIMIT_AS), ("fsize", resource.RLIMIT_FSIZE)):
            soft, hard = resource.getrlimit(which)
            values[f"last-limit-{name}-soft"], values[f"last-limit-{name}-hard"] = soft, hard
    elif group == "last-getcpu":
        oracle["sets"]["last-nodes"] = online_nodes()
    elif group == "last-clock-forms":
        values["last-tai-resolution"] = round(time.clock_getres(11) * 10**9)
        oracle["last-clocks"] = True
        for clock in ALARM_CLOCKS:
            values[f"last-clock-{clock}"] = alarm_clock(clock)
    elif group in ("last-exec-environment", "last-exec-bad-pointers", "last-exec-bad-environment"):
        target = work / "last-image-b"
        target.write_bytes(probe.read_bytes())
        target.chmod(0o700)


def clock_bounds(oracle, side):
    """An alarm clock counts like the clock it is named after. Without one nothing is written."""
    if not oracle.get("last-clocks"):
        return
    for clock, same in ALARM_CLOCKS.items():
        there = oracle["values"][f"last-clock-{clock}"] == 0
        oracle["values"][f"last-clock-{clock}-{side}"] = int(time.clock_gettime(same)) if there else -1