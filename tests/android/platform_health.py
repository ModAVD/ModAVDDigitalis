#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Evidence gate for the disposable SDK emulator, independent of ARM results."""
from datetime import datetime
from pathlib import Path
import re
import subprocess as sp
import time

FEATURES = {"GLDirectMem": "GlDirectMem", "HasSharedSlotsHostMemoryAllocator": "HasSharedSlotsHostMemoryAllocator"}
REQUESTED = ",".join(FEATURES)
EXTENSIONS = {"ANDROID_EMU_read_color_buffer_dma", "ANDROID_EMU_direct_mem",
              "ANDROID_EMU_has_shared_slots_host_memory_allocator"}
SYSTEM_SERVER_COUNT = "sys.system_server.start_count"
MAX_SYSTEM_SERVER_RECHECKS = 3
MAX_FORK_LOG_RECHECKS = 3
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


def connection_dropped(outcome):
    """Whether adb only lost the connection to the device, and did not get a refusal."""
    return re.search(r": closed$|device offline$|device '[^']*' not found$", outcome.strip()) is not None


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
            dropped = connection_dropped(outcome)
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


class MissingForkRecord(ProcessIdentityError):
    """Everything else is right, but the log does not have a child's fork yet."""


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
    if len(primary) != 1 or len(surface) != 1:
        raise ProcessIdentityError(f"Missing/ambiguous main platform process: {candidates}")
    zygote = primary[0]["pid"]
    main_system = [row for row in system if row["ppid"] == zygote]
    if len(main_system) != 1:
        raise ProcessIdentityError(f"Missing/ambiguous zygote-owned system_server: {candidates}")
    if surface[0]["ppid"] != "1":
        raise ProcessIdentityError(f"Unexpected platform parent identity: {candidates}")
    # Non-main same-name rows are not proof of normal forks. They are only
    # candidates for a bounded, independently replayable disappearance check.
    extra_system = [row for row in system if row["pid"] != main_system[0]["pid"]]
    children = []
    forked = [row for row in candidates["zygote64"] if row["pid"] != zygote]
    for row in forked:
        if row["ppid"] != zygote:
            raise ProcessIdentityError(f"Unknown extra zygote candidate: {row}; primary={zygote}")
    for row in forked:
        pid = row["pid"]
        # A normal fork is supported by its live parent link AND the log line
        # from that same primary zygote; a PID from another parent or without
        # the corresponding fork record must fail rather than be ignored.
        pattern = re.compile(rf"^\d\d-\d\d\s+\S+\s+{zygote}\s+\d+\s+\w\s+Zygote\s*:\s*Forked child process {pid}\s*$")
        evidence = [line for line in zygote_log.splitlines() if pattern.search(line)]
        if not evidence:
            raise MissingForkRecord(f"Unknown extra zygote candidate: {row}; primary={zygote}")
        children.append({**row, "fork_log": evidence[-1]})
    pids = {"surfaceflinger": surface[0]["pid"], "system_server": main_system[0]["pid"], "zygote64": zygote}
    return (pids, sorted(children, key=lambda row: int(row["pid"])),
            sorted(extra_system, key=lambda row: int(row["pid"])))


def system_server_stat(raw, pid, parent):
    """Use kernel starttime (field 22, clock ticks) rather than a rounded ps time.

    The receipt retains only the original fields through starttime, not the
    unrelated process-address fields after it.
    """
    match = re.fullmatch(r"(\d+) \(system_server\) (.+)", raw.strip())
    if not match or match[1] != pid:
        raise ProcessIdentityError("Missing or mismatched system_server /proc stat PID/comm")
    fields = match[2].split()  # field 3 (state) through the end
    if (len(fields) < 20 or not re.fullmatch(r"[RSDTtPIWK]", fields[0])
            or any(not re.fullmatch(r"-?\d+", field) for field in fields[1:20])
            or fields[1] != parent
            or not re.fullmatch(r"[1-9]\d*", fields[19])):
        raise ProcessIdentityError("Missing or mismatched system_server parent/starttime")
    return fields[19], f"{pid} (system_server) " + " ".join(fields[:20]) + "\n"


def sample_evidence(raw_ps, zygote_log, clock, stat):
    pids, children, extra = process_identity(raw_ps, zygote_log)
    if len(clock) != 2:
        raise ProcessIdentityError("Missing process snapshot clock/boot ID")
    # Validate that the evidence's one-second intervals can be replayed.
    datetime.strptime(clock[0], "%Y-%m-%dT%H:%M:%SZ")
    ticks, trimmed = system_server_stat(stat, pids["system_server"], pids["zygote64"])
    identity = {"boot_id": clock[1], "pids": pids, "system_server_start_ticks": ticks}
    if not valid_identity(identity):
        raise ProcessIdentityError("Missing primary process identity")
    return {"identity": identity, "children": children, "extra_system_servers": extra,
            "clock": clock}, trimmed


def sample_suffix(tag, index):
    return tag if index == 0 else f"{tag}-recheck-{index}"


def sample_files(directory, prefix, tag, index):
    suffix = sample_suffix(tag, index)
    return {kind: directory / f"{prefix}-{kind}-{suffix}.txt"
            for kind in ("processes", "zygote-log", "clock", "system-server-stat")}


def check_sample_sequence(samples):
    if not 1 <= len(samples) <= 1 + MAX_SYSTEM_SERVER_RECHECKS:
        raise ProcessIdentityError("Missing or too many system_server snapshots")
    first = samples[0]["identity"]
    for i, sample in enumerate(samples):
        if sample["identity"] != first:
            raise ProcessIdentityError("Platform PID/boot changed or system_server starttime changed during recheck")
        if i:
            if not samples[i - 1]["extra_system_servers"]:
                raise ProcessIdentityError("Unnecessary recheck after an unambiguous platform snapshot")
            prior = datetime.strptime(samples[i - 1]["clock"][0], "%Y-%m-%dT%H:%M:%SZ")
            current = datetime.strptime(sample["clock"][0], "%Y-%m-%dT%H:%M:%SZ")
            if (current - prior).total_seconds() < 1:
                raise ProcessIdentityError("System_server rechecks must be at least one second apart")
    if samples[-1]["extra_system_servers"]:
        raise ProcessIdentityError("Extra system_server candidates did not disappear")
    return first


def replay_sequence(directory, prefix, tag, declared, identity):
    if not isinstance(declared, list) or not 1 <= len(declared) <= 1 + MAX_SYSTEM_SERVER_RECHECKS:
        raise ProcessIdentityError("Missing or too many recorded platform snapshots")
    samples = []
    for index, record in enumerate(declared):
        paths = sample_files(directory, prefix, tag, index)
        if not all(path.is_file() for path in paths.values()):
            raise ProcessIdentityError("Missing raw process/zygote/clock/starttime evidence")
        sample, _ = sample_evidence(paths["processes"].read_text(errors="replace"),
                                    paths["zygote-log"].read_text(errors="replace"),
                                    paths["clock"].read_text().splitlines(),
                                    paths["system-server-stat"].read_text(errors="replace"))
        if record != sample:
            raise ProcessIdentityError("Raw process evidence differs from receipt")
        samples.append(sample)
    actual = {p.name for p in directory.glob(f"{prefix}-processes-{tag}-recheck-*.txt")}
    expected = {sample_files(directory, prefix, tag, i)["processes"].name
                for i in range(1, len(samples))}
    if actual != expected:
        raise ProcessIdentityError("Recheck process snapshots differ from receipt")
    if check_sample_sequence(samples) != identity:
        raise ProcessIdentityError("Raw process evidence differs from receipt")
    return samples


def valid_identity(snapshot):
    return (isinstance(snapshot, dict) and isinstance(snapshot.get("pids"), dict)
            and set(snapshot["pids"]) == set(PROCESSES)
            and all(isinstance(pid, str) and re.fullmatch(r"[1-9]\d*", pid)
                    for pid in snapshot["pids"].values())
            and isinstance(snapshot.get("system_server_start_ticks"), str)
            and re.fullmatch(r"[1-9]\d*", snapshot["system_server_start_ticks"])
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
            try:
                recorded = segment.get("process_evidence", {}).get(phase, {})
                replay_sequence(directory, prefix, phase, recorded.get("samples"), segment.get(phase))
            except (OSError, ValueError, KeyError, TypeError, AttributeError) as exc:
                errors.append(f"{prefix}/{phase}: {exc}")

            extension_path = directory / f"{prefix}-surfaceflinger-{phase}.txt"
            receipt_extensions = segment.get("guest_extensions")
            observed = guest_extensions(extension_path.read_text(errors="replace")) if extension_path.is_file() else []
            if (set(observed) != EXTENSIONS or not isinstance(receipt_extensions, dict)
                    or receipt_extensions.get(phase) != observed):
                errors.append(f"{prefix}/{phase}: missing verified guest DMA/direct-memory/shared-slot extensions")
        # Recheck bounded transient-name observations even between endpoints,
        # not just the final clean snapshot. An omitted or unproven sequence
        # cannot disappear into the next planned reboot.
        observations = segment.get("transient_system_servers")
        if not isinstance(observations, list):
            errors.append(f"{prefix}: missing transient system_server observation journal")
        else:
            tags = set()
            for index, obs in enumerate(observations):
                tag = f"observation-{index}"
                try:
                    if obs["tag"] != tag:
                        raise ProcessIdentityError("Unexpected transient observation sequence tag")
                    tags.add(tag)
                    samples = replay_sequence(directory, prefix, tag, obs.get("samples"), segment.get("start"))
                    if len(samples) < 2:
                        raise ProcessIdentityError("Transient observation lacks an actual recheck")
                except (OSError, ValueError, KeyError, TypeError, AttributeError) as exc:
                    errors.append(f"{prefix}/{tag}: {exc}")
            files = {path.name for path in directory.glob(f"{prefix}-processes-observation-*.txt")
                     if "-recheck-" not in path.name}
            wanted = {sample_files(directory, prefix, tag, 0)["processes"].name for tag in tags}
            if files != wanted:
                errors.append(f"{prefix}: transient observation files differ from receipt")
        if segment.get("status") != "passed" or segment.get("errors") != []:
            errors.append(f"{prefix}: platform guard: {segment.get('status')}: {segment.get('errors')}")
    return errors

class PlatformGuard:
    def __init__(self, serial, directory, pause=time.sleep):
        if not re.fullmatch(r"emulator-\d+", serial):
            raise ValueError("Platform guard requires a dedicated SDK emulator serial")
        self.serial = serial
        self.directory = Path(directory)
        self.pause = pause
        self.finished = False
        self.report = {"requested": REQUESTED, "feature_lines": {}, "guest_extensions": {},
                       "start": None, "end": None, "errors": [], "status": "not-reached",
                       "process_evidence": {}, "system_server_counts": {},
                       "prior_boots": [], "transient_system_servers": []}

    def adb(self, *args):
        return sp.check_output(["adb", "-s", self.serial, *args], timeout=30,
                               stderr=sp.STDOUT, text=True, encoding="utf-8", errors="replace")

    def zygote_log(self):
        return self.adb("logcat", "-b", "all", "-d", "-v", "threadtime", "-s", "Zygote:D", "*:S")

    def snapshot(self, phase=None):
        prefix = f"platform-boot-{len(self.report['prior_boots'])}"
        tag = phase
        samples = []
        observation = None
        for index in range(1 + MAX_SYSTEM_SERVER_RECHECKS):
            clock = [self.adb("shell", "date", "-u", "+%Y-%m-%dT%H:%M:%SZ").strip(),
                     self.adb("shell", "cat", "/proc/sys/kernel/random/boot_id").strip()]
            raw_ps = self.adb("shell", "ps", "-A", "-o", "PID,PPID,NAME,ARGS")
            zygote_log = self.zygote_log()
            stat = ""

            def save_sample(label):
                paths = sample_files(self.directory, prefix, label, index)
                paths["processes"].write_text(raw_ps, encoding="utf-8")
                paths["zygote-log"].write_text(zygote_log, encoding="utf-8")
                paths["clock"].write_text("\n".join(clock) + "\n", encoding="utf-8")
                paths["system-server-stat"].write_text(stat, encoding="utf-8")

            try:
                # A child is in the process table before its fork is in the log.
                # Read only the log again, a few times. The process table stays
                # the same, and the last log is the evidence that is kept.
                for _ in range(MAX_FORK_LOG_RECHECKS):
                    try:
                        process_identity(raw_ps, zygote_log)
                        break
                    except MissingForkRecord:
                        self.pause(1)
                        zygote_log = self.zygote_log()
                pids, _, extra = process_identity(raw_ps, zygote_log)
                if tag is None and extra:
                    tag = f"observation-{len(self.report['transient_system_servers'])}"
                    observation = {"tag": tag, "samples": samples}
                    self.report["transient_system_servers"].append(observation)
                raw_stat = self.adb("shell", "cat", f"/proc/{pids['system_server']}/stat")
                # Retain exactly the observed prefix even on a mismatch. Do not
                # save the unrelated process-address fields after starttime.
                head, sep, tail = raw_stat.strip().rpartition(") ")
                stat = (head + sep + " ".join(tail.split()[:20]) + "\n") if sep else ""
                _, stat = system_server_stat(stat, pids["system_server"], pids["zygote64"])
                sample, _ = sample_evidence(raw_ps, zygote_log, clock, stat)
                samples.append(sample)
                identity = sample["identity"]
                if self.report["start"] is not None and identity != self.report["start"]:
                    raise ProcessIdentityError("Platform PID/boot changed or system_server starttime changed")
                if identity != samples[0]["identity"]:
                    raise ProcessIdentityError("Platform PID/boot changed or system_server starttime changed during recheck")
                if not extra:
                    identity = check_sample_sequence(samples)
                elif index == MAX_SYSTEM_SERVER_RECHECKS:
                    raise ProcessIdentityError("Extra system_server candidates did not disappear")
            except (OSError, ValueError, sp.SubprocessError) as exc:
                save_sample(tag if tag is not None else f"failed-{time.time_ns()}")
                if phase is not None:
                    self.report["process_evidence"][phase] = {"samples": samples}
                elif isinstance(exc, ProcessIdentityError) or observation is not None:
                    # An ambiguous identity during a case cannot disappear into
                    # the next clean endpoint, even if a caller catches it.
                    self.report["errors"].append(f"Platform observation failed: {exc}")
                raise
            if tag is not None:
                save_sample(tag)
            if phase is not None:
                self.report["process_evidence"][phase] = {"samples": samples}
            if not extra:
                return identity
            # Re-observe just the extra same-name candidate, not any failed
            # case, service restart or unknown zygote/SurfaceFlinger identity.
            self.pause(1)
        raise AssertionError("bounded system_server recheck fell through")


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
        # No test retry or waiting for a replacement main process. A bounded
        # same-name observation is the one exception. Keep the first terminal
        # evidence if finally runs after a failed before_planned_reboot.
        if self.finished:
            return
        self.finished = True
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
            {key: self.report[key] for key in ("start", "end", "errors", "status", "guest_extensions",
                                              "process_evidence", "system_server_counts", "transient_system_servers")})
        self.report.update(start=None, end=None, errors=[], guest_extensions={}, process_evidence={},
                           system_server_counts={}, transient_system_servers=[], status="not-reached")
        self.finished = False
