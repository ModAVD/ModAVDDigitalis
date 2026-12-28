#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Evidence gate for the disposable SDK emulator, independent of ARM results."""
from pathlib import Path
import re
import subprocess as sp
import time

FEATURE = "HasSharedSlotsHostMemoryAllocator"
PROCESSES = ("surfaceflinger", "system_server", "zygote64")
PROC_PATTERN = r"(?:surfaceflinger|system_server|zygote64)"
FEATURE_PATTERN = re.compile(r"Feature '" + FEATURE + r"'.*\bis overridden to 'disabled'")
CRASH_PATTERNS = [
    re.compile(r"Fatal signal .*\bpid\s+\d+\s+\((?:/system/bin/)?" + PROC_PATTERN + r"\)"),
    re.compile(r"\b(?:Executable|Cmdline):\s*(?:/system/bin/)?" + PROC_PATTERN + r"\s*$"),
    re.compile(r"\bProcess:\s*" + PROC_PATTERN + r",\s*PID:"),
    re.compile(r">>>\s*(?:/system/bin/)?" + PROC_PATTERN + r"\s*<<<"),
]


def feature_lines(text):
    return [line for line in text.splitlines() if FEATURE_PATTERN.search(line)]


def crash_lines(text):
    return [line for line in text.splitlines() if any(pattern.search(line) for pattern in CRASH_PATTERNS)]


def valid_identity(snapshot):
    return (isinstance(snapshot, dict) and isinstance(snapshot.get("pids"), dict)
            and set(snapshot["pids"]) == set(PROCESSES)
            and all(isinstance(pid, str) and re.fullmatch(r"[1-9]\d*", pid)
                    for pid in snapshot["pids"].values())
            and isinstance(snapshot.get("boot_id"), str)
            and re.fullmatch(r"[0-9a-f-]{36}", snapshot["boot_id"]))


def health_errors(health, directory):
    """Recheck the raw receipt artifacts, not just a self-reported pass bit."""
    errors = []
    if not isinstance(health, dict):
        return ["Missing platform health receipt"]
    log = directory / "emulator.log"
    line = health.get("feature_line")
    if (health.get("requested") != "-" + FEATURE or not isinstance(line, str)
            or not log.is_file() or line not in feature_lines(log.read_text(errors="replace"))):
        errors.append(f"Missing original {FEATURE} disabled override line")
    if not valid_identity(health.get("start")) or not valid_identity(health.get("end")):
        errors.append("Missing/ambiguous platform PID or boot identity")
    elif health["start"] != health["end"]:
        errors.append(f"Platform PID/boot changed: {health['start']} -> {health['end']}")
    for phase in ("start", "end"):
        path = directory / f"platform-crash-{phase}.txt"
        if not path.is_file():
            errors.append(f"Missing platform crash buffer: {phase}")
            continue
        crashes = crash_lines(path.read_text(errors="replace"))
        if crashes:
            errors.extend(f"Platform crash ({phase}): {line}" for line in crashes)
    if health.get("status") != "passed" or health.get("errors") != []:
        errors.append(f"Platform guard: {health.get('status')}: {health.get('errors')}")
    return errors


class PlatformGuard:
    def __init__(self, serial, directory):
        if not re.fullmatch(r"emulator-\d+", serial):
            raise ValueError("Platform guard requires a dedicated SDK emulator serial")
        self.serial = serial
        self.directory = Path(directory)
        self.report = {"requested": "-" + FEATURE, "feature_line": None,
                       "start": None, "end": None, "errors": [], "status": "not-reached"}

    def adb(self, *args):
        return sp.check_output(["adb", "-s", self.serial, *args], timeout=30,
                               stderr=sp.STDOUT, text=True, encoding="utf-8", errors="replace")

    def snapshot(self):
        return {"boot_id": self.adb("shell", "cat", "/proc/sys/kernel/random/boot_id").strip(),
                "pids": {name: self.adb("shell", "pidof", name).strip() for name in PROCESSES}}

    def check_feature(self):
        log = self.directory / "emulator.log"
        matches = feature_lines(log.read_text(errors="replace"))
        if not matches:
            raise ValueError(f"No original emulator log line overriding {FEATURE} to disabled")
        self.report["feature_line"] = matches[-1]

    def capture(self, phase):
        text = self.adb("logcat", "-b", "crash", "-d")
        (self.directory / f"platform-crash-{phase}.txt").write_text(text, encoding="utf-8")
        return crash_lines(text)

    def begin(self):
        try:
            self.check_feature()
            deadline = time.monotonic() + 100
            previous = None
            same_since = None
            while time.monotonic() < deadline:
                try:
                    current = self.snapshot()
                    ready = (valid_identity(current)
                             and self.adb("shell", "getprop", "sys.boot_completed").strip() == "1"
                             and self.adb("shell", "service", "check", "activity").strip().endswith(": found")
                             and self.adb("shell", "service", "check", "package").strip().endswith(": found"))
                except (OSError, sp.SubprocessError):
                    ready = False
                if ready and current == previous:
                    if time.monotonic() - same_since >= 3:
                        self.report["start"] = current
                        break
                elif ready:
                    previous, same_since = current, time.monotonic()
                else:
                    previous, same_since = None, None
                time.sleep(1)
            else:
                raise TimeoutError("Platform services did not become ready with one stable PID each")
            crashes = self.capture("start")
            if crashes:
                raise ValueError("Platform process crashed before acceptance start: " + "\n".join(crashes))
            self.report["status"] = "running"
        except (OSError, ValueError, sp.SubprocessError) as exc:
            self.report["errors"].append(str(exc))
            self.report["status"] = "environment-failed"
            raise

    def finish(self):
        # No waiting/retry after the last result: observe the current platform,
        # even if a test or the initial setup failed.
        try:
            self.report["end"] = self.snapshot()
        except (OSError, ValueError, sp.SubprocessError) as exc:
            self.report["errors"].append(f"End snapshot: {exc}")
        try:
            crashes = self.capture("end")
            self.report["errors"].extend(f"Platform process crashed: {line}" for line in crashes)
        except (OSError, ValueError, sp.SubprocessError) as exc:
            self.report["errors"].append(f"End crash log: {exc}")
        if not valid_identity(self.report["start"]) or not valid_identity(self.report["end"]):
            self.report["errors"].append("Missing/ambiguous platform PID or boot identity")
        elif self.report["start"] != self.report["end"]:
            self.report["errors"].append(f"Platform PID/boot changed: {self.report['start']} -> {self.report['end']}")
        if not self.report["feature_line"]:
            self.report["errors"].append("Feature override was not verified")
        self.report["status"] = "environment-failed" if self.report["errors"] else "passed"

