# SPDX-License-Identifier: Apache-2.0
"""Send one signal only after our own Popen child is sleeping in the target call."""
import os
from pathlib import Path
import signal
import struct
import time


def deliver(proc, work, oracle):
    group = oracle["d13-wait"]
    arch = os.uname().machine
    table = {"aarch64": {"epoll": (22,), "suspend": (133,)},
             "x86_64": {"epoll": (232, 281), "suspend": (130,)}}
    if arch not in table:
        raise ValueError(f"No reviewed D13 syscall identity for {arch}")
    kind = group.removeprefix("d13-wait-")
    numbers = table[arch][kind]
    marker, state = work / "d13-armed", Path("/proc") / str(proc.pid)
    end = time.monotonic() + 30
    while proc.poll() is None and time.monotonic() < end:
        try:
            fd, = struct.unpack("<q", marker.read_bytes())
            words = (state / "syscall").read_text().split()
            # Last ')' terminates the potentially space-containing comm field.
            status = (state / "stat").read_text().rsplit(")", 1)[1].split()[0]
            if not words or words[0] == "running" or status != "S":
                time.sleep(.005)
                continue
            nr = int(words[0])
            if nr not in numbers:
                time.sleep(.005)
                continue
            args = [int(x, 0) for x in words[1:7]]
            if kind == "epoll" and (fd < 0 or args[0] != fd or args[2] != 1):
                time.sleep(.005)
                continue
            if kind == "suspend" and (fd != -1 or args[1] != 8):
                time.sleep(.005)
                continue
            sig = signal.SIGUSR2 if oracle.get("d13-wrong-stimulus") else signal.SIGUSR1
            proc.send_signal(sig)
            oracle["d13-observed-wait"] = {"kind": kind, "arch": arch, "syscall": nr,
                                            "sleep": status, "signal": int(sig)}
            return
        except (FileNotFoundError, ProcessLookupError, struct.error):
            time.sleep(.005)
    raise RuntimeError(f"No observed sleeping D13 {kind} call; did not send a signal")
