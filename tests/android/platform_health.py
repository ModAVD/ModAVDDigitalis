#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Evidence gate for the disposable SDK emulator, independent of ARM results."""
from pathlib import Path
import re
import subprocess as sp
import time

FEATURES = {"GLDirectMem": "GlDirectMem", "HasSharedSlotsHostMemoryAllocator": "HasSharedSlotsHostMemoryAllocator"}
REQUESTED = ",".join(FEATURES)
EXTENSIONS = {"ANDROID_EMU_read_color_buffer_dma", "ANDROID_EMU_direct_mem",
              "ANDROID_EMU_has_shared_slots_host_memory_allocator"}
SYSTEM_SERVER_COUNT = "sys.system_server.start_count"
PROCESSES = ("surfaceflinger", "system_server", "zygote64")
PROC_PATTERN = r"(?:surfaceflinger|system_server|zygote64)"
CRASH_PATTERNS = [
    re.compile(r"\*\*\* FATAL EXCEPTION IN SYSTEM PROCESS"),
    re.compile(r"\*\*\* WATCHDOG KILLING SYSTEM PROCESS"),
    re.compile(r"Fatal signal .*\bpid\s+\d+\s+\((?:/system/bin/)?" + PROC_PATTERN + r"\)"),
    re.compile(r"\b(?:Executable|Cmdline):\s*(?:/system/bin/)?" + PROC_PATTERN + r"\s*$"),
    re.compile(r"\bProcess:\s*" + PROC_PATTERN + r",\s*PID:"),
    re.compile(r">>>\s*(?:/system/bin/)?" + PROC_PATTERN + r"\s*<<<"),
]


def restart_adbd(adb, command, record, attempts=5, pause=time.sleep):
    """Restart adbd with "root" or "unroot". The restart it asks for, or the one
    just after boot, can cut the connection before the answer arrives. Repeating
    the request has no other effect, so a dropped connection is retried a few
    times; a refusal or any other error is not."""
    wanted = {"root": "0", "unroot": "2000"}[command]
    for attempt in range(1, attempts + 1):
        dropped = False
        try:
            reply = adb(command).strip()
            adb("wait-for-device", timeout=240)
            uid = adb("shell", "id", "-u").strip()
            outcome = f"{reply}; uid {uid}"
        except ValueError as error:
            uid, outcome = None, str(error).strip()
            dropped = re.search(r": closed$|device offline$|device '[^']*' not found$", outcome) is not None
        record(f"attempt {attempt}: {outcome}\n")
        if uid == wanted:
            return
        if "cannot run as root" in outcome or (uid is None and not dropped):
            raise ValueError(f"adb {command} failed: {outcome}")
        if attempt < attempts:
            pause(2)
    raise ValueError(f"adb {command} did not succeed in {attempts} attempts: {outcome}")


def feature_lines(text):
    """Use final gfxstream values, not the initial INI or CLI override alone."""
    lines = text.splitlines()
    result = {}
    for feature, gfx_name in FEATURES.items():
        overrides = [line for line in lines if re.search(
            rf"Feature '{feature}'.*\bis overridden to '(?:enabled|disabled)'", line)]
        effective = [line for line in lines if re.search(
            rf"\bgfxstreamFeature:{gfx_name}\s*=\s*[01]\s*$", line)]
        if (overrides and effective and overrides[-1].endswith("'enabled'")
                and re.search(r"=\s*1\s*$", effective[-1])):
            result[feature] = {"override": overrides[-1], "effective": effective[-1]}
    return result


def guest_extensions(text):
    # dumpsys SurfaceFlinger reports GLES extensions as token lists.
    # Require exact tokens in that list, never a generic success string.
    return sorted(EXTENSIONS.intersection(
        token for line in text.splitlines() if "GL_EXT_" in line for token in line.split()))

def crash_lines(text):
    return [line for line in text.splitlines() if any(pattern.search(line) for pattern in CRASH_PATTERNS)]


class ProcessIdentityError(ValueError):
    pass


def process_identity(raw_ps, zygote_log):
    """Distinguish init's primary zygote from a proven, still-forking child.

    pidof can report a child before it sets its final app name. Never choose
    one arbitrary PID: require exactly one init-owned primary, the system_server
    child's parent, a unique init-owned SurfaceFlinger, and explicit proof of
    every other zygote-named candidate from both its PPID and the primary's
    native fork record.
    """
    lines = raw_ps.splitlines()
    if not lines or lines[0].split() != ["PID", "PPID", "NAME", "ARGS"]:
        raise ProcessIdentityError("Missing complete PID/PPID/NAME/ARGS process snapshot")
    candidates = {name: [] for name in PROCESSES}
    seen = set()
    for line in lines[1:]:
        cols = line.split(maxsplit=3)
        if len(cols) < 3 or not all(re.fullmatch(r"\d+", col) for col in cols[:2]):
            raise ProcessIdentityError(f"Malformed process row: {line}")
        pid, parent, name = cols[:3]
        if pid in seen:
            raise ProcessIdentityError(f"Duplicate PID in process snapshot: {pid}")
        seen.add(pid)
        first_arg = cols[3].split(maxsplit=1)[0] if len(cols) == 4 and cols[3] else ""
        names = {name.rsplit("/", 1)[-1], first_arg.rsplit("/", 1)[-1]}
        for candidate in names.intersection(PROCESSES):
            candidates[candidate].append({"pid": pid, "ppid": parent, "row": line})
    primary = [row for row in candidates["zygote64"] if row["ppid"] == "1"]
    surface = candidates["surfaceflinger"]
    system = candidates["system_server"]
    if len(primary) != 1 or len(surface) != 1 or len(system) != 1:
        raise ProcessIdentityError(f"Missing/ambiguous main platform process: {candidates}")
    zygote = primary[0]["pid"]
    if surface[0]["ppid"] != "1" or system[0]["ppid"] != zygote:
        raise ProcessIdentityError(f"Unexpected platform parent identity: {candidates}")
    children = []
    for row in candidates["zygote64"]:
        pid = row["pid"]
        if pid == zygote:
            continue
        # A normal fork is supported by its live parent link AND the log line
        # from that same primary zygote; a PID from another parent or without
        # the corresponding fork record must fail rather than be ignored.
        pattern = re.compile(rf"^\d\d-\d\d\s+\S+\s+{zygote}\s+\d+\s+\w\s+Zygote\s*:\s*Forked child process {pid}\s*$")
        evidence = [line for line in zygote_log.splitlines() if pattern.search(line)]
        if row["ppid"] != zygote or not evidence:
            raise ProcessIdentityError(f"Unknown extra zygote candidate: {row}; primary={zygote}")
        children.append({**row, "fork_log": evidence[-1]})
    pids = {"surfaceflinger": surface[0]["pid"], "system_server": system[0]["pid"], "zygote64": zygote}
    return pids, sorted(children, key=lambda row: int(row["pid"]))


def valid_identity(snapshot):
    return (isinstance(snapshot, dict) and isinstance(snapshot.get("pids"), dict)
            and set(snapshot["pids"]) == set(PROCESSES)
            and all(isinstance(pid, str) and re.fullmatch(r"[1-9]\d*", pid)
                    for pid in snapshot["pids"].values())
            and isinstance(snapshot.get("boot_id"), str)
            and re.fullmatch(r"[0-9a-f-]{36}", snapshot["boot_id"]))


def health_errors(health, directory, require_prior=False):
    """Recheck raw receipts for every boot, including before bridge install."""
    errors = []
    if not isinstance(health, dict):
        return ["Missing platform health receipt"]
    log = directory / "emulator.log"
    recorded = health.get("feature_lines")
    actual = feature_lines(log.read_text(errors="replace")) if log.is_file() else {}
    if (health.get("requested") != REQUESTED or set(actual) != set(FEATURES)
            or recorded != actual):
        errors.append("Missing actual enabled GLDirectMem/shared-slot override and gfxstream values")
    prior = health.get("prior_boots")
    if not isinstance(prior, list) or (require_prior and not prior):
        errors.append("Missing pre-reboot platform health evidence")
        prior = []
    if prior and not require_prior:
        errors.append("Unexpected planned reboot in boot shard")
    boot_ids = set()
    for index, segment in enumerate([*prior, health]):
        prefix = f"platform-boot-{index}"
        if not isinstance(segment, dict):
            errors.append(f"{prefix}: invalid boot segment")
            continue
        if not valid_identity(segment.get("start")) or not valid_identity(segment.get("end")):
            errors.append(f"{prefix}: missing/ambiguous platform PID or boot identity")
        elif segment["start"] != segment["end"]:
            errors.append(f"{prefix}: platform PID/boot changed: {segment['start']} -> {segment['end']}")
        else:
            boot_id = segment["start"]["boot_id"]
            if boot_id in boot_ids:
                errors.append(f"{prefix}: expected planned reboot did not change boot ID")
            boot_ids.add(boot_id)
        for phase in ("start", "end"):
            path = directory / f"{prefix}-crash-{phase}.txt"
            if not path.is_file():
                errors.append(f"{prefix}: missing platform crash buffer: {phase}")
                continue
            crashes = crash_lines(path.read_text(errors="replace"))
            if crashes:
                errors.extend(f"Platform crash ({prefix}/{phase}): {line}" for line in crashes)
            system_path = directory / f"{prefix}-system-{phase}.txt"
            count_path = directory / f"{prefix}-system-server-count-{phase}.txt"
            if not system_path.is_file():
                errors.append(f"{prefix}/{phase}: missing raw system log")
            else:
                errors.extend(f"Platform crash ({prefix}/{phase} system): {line}"
                              for line in crash_lines(system_path.read_text(errors="replace")))
            counts = segment.get("system_server_counts")
            actual_count = count_path.read_text().strip() if count_path.is_file() else None
            if (actual_count != "1" or not isinstance(counts, dict) or counts.get(phase) != actual_count):
                errors.append(f"{prefix}/{phase}: system_server start count must be exactly 1; observed {actual_count!r}")
            process_path = directory / f"{prefix}-processes-{phase}.txt"
            zygote_path = directory / f"{prefix}-zygote-log-{phase}.txt"
            clock_path = directory / f"{prefix}-clock-{phase}.txt"
            if not all(p.is_file() for p in (process_path, zygote_path, clock_path)):
                errors.append(f"{prefix}/{phase}: missing raw process/zygote/clock evidence")
            else:
                try:
                    pids, children = process_identity(process_path.read_text(errors="replace"),
                                                      zygote_path.read_text(errors="replace"))
                    clock = clock_path.read_text().splitlines()
                    evidence = {"children": children, "clock": clock}
                    recorded_processes = segment.get("process_evidence")
                    identity = segment.get(phase)
                    if (not valid_identity(identity) or identity["pids"] != pids
                            or len(clock) != 2 or not clock[0]
                            or clock[1] != identity["boot_id"]
                            or not isinstance(recorded_processes, dict)
                            or recorded_processes.get(phase) != evidence):
                        errors.append(f"{prefix}/{phase}: raw process evidence differs from receipt")
                except ValueError as exc:
                    errors.append(f"{prefix}/{phase}: {exc}")
            extension_path = directory / f"{prefix}-surfaceflinger-{phase}.txt"
            receipt_extensions = segment.get("guest_extensions")
            observed = guest_extensions(extension_path.read_text(errors="replace")) if extension_path.is_file() else []
            if (set(observed) != EXTENSIONS or not isinstance(receipt_extensions, dict)
                    or receipt_extensions.get(phase) != observed):
                errors.append(f"{prefix}/{phase}: missing verified guest DMA/direct-memory/shared-slot extensions")
        if segment.get("status") != "passed" or segment.get("errors") != []:
            errors.append(f"{prefix}: platform guard: {segment.get('status')}: {segment.get('errors')}")
    return errors

class PlatformGuard:
    def __init__(self, serial, directory):
        if not re.fullmatch(r"emulator-\d+", serial):
            raise ValueError("Platform guard requires a dedicated SDK emulator serial")
        self.serial = serial
        self.directory = Path(directory)
        self.report = {"requested": REQUESTED, "feature_lines": {}, "guest_extensions": {},
                       "start": None, "end": None, "errors": [], "status": "not-reached",
                       "process_evidence": {}, "system_server_counts": {},
                       "prior_boots": []}

    def adb(self, *args):
        return sp.check_output(["adb", "-s", self.serial, *args], timeout=30,
                               stderr=sp.STDOUT, text=True, encoding="utf-8", errors="replace")

    def snapshot(self, phase=None):
        boot_id = self.adb("shell", "cat", "/proc/sys/kernel/random/boot_id").strip()
        clock = self.adb("shell", "date", "-u", "+%Y-%m-%dT%H:%M:%SZ").strip()
        raw_ps = self.adb("shell", "ps", "-A", "-o", "PID,PPID,NAME,ARGS")
        zygote_log = self.adb("logcat", "-b", "all", "-d", "-v", "threadtime", "-s", "Zygote:D", "*:S")
        if phase is not None:
            prefix = f"platform-boot-{len(self.report['prior_boots'])}"
            (self.directory / f"{prefix}-processes-{phase}.txt").write_text(raw_ps, encoding="utf-8")
            (self.directory / f"{prefix}-zygote-log-{phase}.txt").write_text(zygote_log, encoding="utf-8")
            (self.directory / f"{prefix}-clock-{phase}.txt").write_text(clock + "\n" + boot_id + "\n")
        try:
            pids, children = process_identity(raw_ps, zygote_log)
        except ProcessIdentityError:
            if phase is None:
                prefix = f"platform-boot-{len(self.report['prior_boots'])}-failed-{time.time_ns()}"
                (self.directory / f"{prefix}-processes.txt").write_text(raw_ps, encoding="utf-8")
                (self.directory / f"{prefix}-zygote-log.txt").write_text(zygote_log, encoding="utf-8")
                (self.directory / f"{prefix}-clock.txt").write_text(clock + "\n" + boot_id + "\n")
            raise
        if phase is not None:
            self.report["process_evidence"][phase] = {"children": children, "clock": [clock, boot_id]}
        return {"boot_id": boot_id, "pids": pids}

    def check_feature(self):
        log = self.directory / "emulator.log"
        matches = feature_lines(log.read_text(errors="replace"))
        self.report["feature_lines"] = matches
        if set(matches) != set(FEATURES):
            raise ValueError(f"Gfxstream did not actually enable both requested features: {matches}")

    def capture(self, phase):
        text = self.adb("logcat", "-b", "crash", "-d")
        index = len(self.report["prior_boots"])
        (self.directory / f"platform-boot-{index}-crash-{phase}.txt").write_text(text, encoding="utf-8")
        errors = [f"Platform process crashed: {line}" for line in crash_lines(text)]
        system = self.adb("logcat", "-b", "system", "-d")
        (self.directory / f"platform-boot-{index}-system-{phase}.txt").write_text(system, encoding="utf-8")
        errors.extend(f"Platform process crashed: {line}" for line in crash_lines(system))
        count = self.adb("shell", "getprop", SYSTEM_SERVER_COUNT)
        (self.directory / f"platform-boot-{index}-system-server-count-{phase}.txt").write_text(count, encoding="utf-8")
        self.report["system_server_counts"][phase] = count.strip()
        if count.strip() != "1":
            errors.append(f"system_server start count must be exactly 1; observed {count.strip()!r}")
        sf = self.adb("shell", "dumpsys", "SurfaceFlinger")
        (self.directory / f"platform-boot-{index}-surfaceflinger-{phase}.txt").write_text(sf, encoding="utf-8")
        observed = guest_extensions(sf)
        self.report["guest_extensions"][phase] = observed
        if set(observed) != EXTENSIONS:
            errors.append(f"Missing guest DMA/direct-memory/shared-slot extensions: {sorted(EXTENSIONS - set(observed))}")
        return errors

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
                        self.report["start"] = self.snapshot("start")
                        if self.report["start"] != current:
                            raise ValueError("Platform identity changed while recording start evidence")
                        break
                elif ready:
                    previous, same_since = current, time.monotonic()
                else:
                    previous, same_since = None, None
                time.sleep(1)
            else:
                raise TimeoutError("Platform services did not become ready with one stable PID each")
            failures = self.capture("start")
            if failures:
                raise ValueError("Platform failed before acceptance start: " + "\n".join(failures))
            self.report["status"] = "running"
        except (OSError, ValueError, sp.SubprocessError) as exc:
            self.report["errors"].append(str(exc))
            self.report["status"] = "environment-failed"
            raise

    def finish(self):
        # No waiting/retry after the last result: observe the current platform,
        # even if a test or the initial setup failed.
        try:
            self.report["end"] = self.snapshot("end")
        except (OSError, ValueError, sp.SubprocessError) as exc:
            self.report["errors"].append(f"End snapshot: {exc}")
        try:
            self.report["errors"].extend(self.capture("end"))
        except (OSError, ValueError, sp.SubprocessError) as exc:
            self.report["errors"].append(f"End crash log: {exc}")
        if not valid_identity(self.report["start"]) or not valid_identity(self.report["end"]):
            self.report["errors"].append("Missing/ambiguous platform PID or boot identity")
        elif self.report["start"] != self.report["end"]:
            self.report["errors"].append(f"Platform PID/boot changed: {self.report['start']} -> {self.report['end']}")
        try:
            self.check_feature()
        except (OSError, ValueError) as exc:
            self.report["errors"].append(f"Final host features: {exc}")
        self.report["status"] = "environment-failed" if self.report["errors"] else "passed"


    def before_planned_reboot(self):
        # Seal every earlier boot before adb reboot clears its crash history.
        # A platform failure here must block the reboot/bridge test, not vanish.
        self.finish()
        if self.report["status"] != "passed":
            raise ValueError(f"Platform failed before planned reboot: {self.report['errors']}")
        self.report["prior_boots"].append(
            {key: self.report[key] for key in ("start", "end", "errors", "status", "guest_extensions", "process_evidence", "system_server_counts")})
        self.report.update(start=None, end=None, errors=[], guest_extensions={}, process_evidence={}, system_server_counts={}, status="not-reached")
