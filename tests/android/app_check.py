#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Install the exact component in a disposable hosted AVD and test its app ABI."""
import argparse
import base64
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile
import time
import zipfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from coverage import names
import d12_known
import d12_oracle
import d12_program
from platform_health import PlatformGuard, ProcessIdentityError, connection_dropped, restart_adbd
from upstream import check as upstream_check, resolve as resolve_check
from upstream import d12_ndk
REPO = HERE.parents[1]
sys.path.insert(0, str(REPO / "tests/programs"))
import argv0_fixture
PACKAGE = "org.modavd.digitalis.testapp"
REMOTE = "/data/local/tmp/digitalis-system-ci"
LIBRARY = "system/lib64/libberberis_arm64.so"
RUNNER = "system/bin/berberis_program_runner_binfmt_misc_arm64"
STOCK_RUNNER = "system/bin/ndk_translation_program_runner_binfmt_misc_arm64"
JNIVALS = {
    "boolean": "false|1|true;true|2|false",
    "byte": "-87|1|-101",
    "char": "8877|1|9abc",
    "short": "-28783|1|-30000",
    "int": "31276638|1|12345678",
    "long": "227446dbd98fbda|1|123456789abcdef0",
    "float": "c0500000|1|bfa00000",
    "double": "c020800000000000|1|3ff2000000000000",
    "object": "arm64-\u4e2d|java|native|1|true:arm64-\u4e2d",
    "void": "void|1|1d3b5977",
    "stack-args": "89797|1|44880;-3945|1|-1991",
    "register-natives": "1122334455667788",
    "attach": "-2,0,0,4667,0,-2|1|4660",
    "exception": "java.lang.RuntimeException:probe-from-native|1|java-threw",
    # As libsigchain does it on a device: the handler ran for both faults and is still there.
    "one-shot-fault": "2,1;2,1;"
}

def component_hashes(component):
    """The component's own list, which must name exactly the expected files."""
    with zipfile.ZipFile(component) as archive:
        manifest = archive.read("SHA256SUMS")
    entries = dict(line.split("  ", 1)[::-1] for line in manifest.decode().splitlines())
    if sorted(entries) != (REPO / "component-files.txt").read_text().splitlines():
        raise ValueError("Wrong component file list")
    return manifest, entries


def extract(component, dest):
    manifest, entries = component_hashes(component)
    with zipfile.ZipFile(component) as archive:
        paths = [name for name in archive.namelist() if name.startswith("system/")]
        if sorted(paths) != sorted(entries):
            raise ValueError("Duplicate, missing or extra component member")
        for path in paths:
            if not re.fullmatch(r"system/(?:[A-Za-z0-9_@.+-]+/)*[A-Za-z0-9_@.+-]+", path) or ".." in path.split("/"):
                raise ValueError(f"Invalid component path {path}")
            payload = archive.read(path)
            if hashlib.sha256(payload).hexdigest() != entries[path]:
                raise ValueError(f"Wrong component member {path}")
            target = dest / path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(payload)
    (dest / "SHA256SUMS").write_bytes(manifest)
    return entries


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--component", type=Path, required=True)
    parser.add_argument("--apk", type=Path)
    parser.add_argument("--program-reference", type=Path)
    parser.add_argument("--d12-program-artifacts", type=Path)
    parser.add_argument("--upstream-suite", choices=(*upstream_check.ENTRIES, "resolve"))
    parser.add_argument("--upstream-artifacts", type=Path)
    parser.add_argument("--report", type=Path, required=True)
    args = parser.parse_args()
    serial = os.environ["ANDROID_SERIAL"]
    if not re.fullmatch(r"emulator-\d+", serial):
        raise SystemExit("Pass only a dedicated new Android emulator serial")
    out = args.report.parent
    _, expected_hashes = component_hashes(args.component)
    bridge_expected = {
        "property": "libberberis_arm64.so", "isa": "x86_64", "selinux": "Enforcing",
        "boot_completed": "1", "bridge_mapped": True, "stock_mapped": False,
        "component_hashes": expected_hashes, "stock_runner_hash": expected_hashes[RUNNER],
        "binfmt": {key: {"enabled": True, "hash": expected_hashes[RUNNER]}
                   for key in ("arm64_exe", "arm64_dyn")},
        "labels": True,
    }
    app_expected = {"abi": "arm64-v8a", "marker": "ready:108",
                    "bridge_mapped": True, "stock_mapped": False, "native_mapped": True}
    if args.program_reference:
        if args.upstream_suite or args.apk:
            raise ValueError("Program shard is independent of APK/upstream suites")
        native = argv0_fixture.read_reference(args.program_reference / "argv0",
                                               args.program_reference / "probe")
        # A pending case runs too. Its receipt is kept, but it can neither pass nor fail the run.
        pending = names((HERE / "not-yet-tested.txt").read_text(), "pending")
        all_expected = {f"program:exec-argv0-{case}": row["actual"]
                        for case, row in native["cases"].items() if f"program:exec-argv0-{case}" not in pending}
        shard = "program"
    elif args.upstream_suite:
        if not args.upstream_artifacts:
            raise ValueError("Upstream shard requires verified test artifacts")
        manifest, _ = upstream_check.checked_artifacts(args.upstream_artifacts, args.upstream_suite)
        if args.upstream_suite == "resolve":
            all_expected = {key: resolve_check.expected(key) for key in sorted(resolve_check.selected())}
        else:
            all_expected = upstream_check.measurements(
                args.upstream_suite, upstream_check.expected_rows(manifest, args.upstream_suite))
        shard = f"upstream-{args.upstream_suite}"
    else:
        if not args.apk:
            raise ValueError("App shard requires the ARM64 APK fixture")
        all_expected = {"bridge:zygote-pr-hash": bridge_expected, "app:apk-arm64": app_expected}
        all_expected.update({f"jni:{key}": val for key, val in JNIVALS.items()})
        shard = "app"
    results = {key: {"entry": key, "expected": expected, "actual": None, "status": "not-reached"}
               for key, expected in all_expected.items()}
    report = {"shard": shard, "gpu_requested": os.environ["ANDROID_TEST_GPU_MODE"],
              "sdk": json.loads(os.environ["ANDROID_TEST_SDK_JSON"]),
              "results": list(results.values())}
    if args.upstream_suite or args.program_reference:
        report["bridge_setup"] = {"entry": "bridge:zygote-pr-hash", "expected": bridge_expected,
                                  "actual": None, "status": "not-reached"}
    guard = PlatformGuard(serial, out)
    report["platform_health"] = guard.report

    def save():
        tmp = args.report.with_suffix(".partial")
        tmp.write_text(json.dumps(report, indent=2, ensure_ascii=True) + "\n")
        tmp.replace(args.report)
    save()

    def adb(*cmd, timeout=120, log=None):
        completed = sp.run(["adb", "-s", serial, *map(str, cmd)], timeout=timeout,
                           stdout=sp.PIPE, stderr=sp.STDOUT, text=True, encoding="utf-8",
                           errors="replace")
        if log:
            (out / log).write_text(completed.stdout, encoding="utf-8")
        if completed.returncode:
            raise ValueError(f"adb {cmd[0]} returned {completed.returncode}: {completed.stdout[-2000:]}")
        return completed.stdout

    def prop(name):
        return adb("shell", "getprop", name).strip()

    def reboot_and_wait():
        old = adb("shell", "cat", "/proc/sys/kernel/random/boot_id").strip()
        guard.before_planned_reboot()
        save()
        try:
            adb("reboot")
        except ValueError as error:
            # The device can go away before it answers. The new boot ID below
            # tells whether it did restart.
            (out / f"adb-reboot-{len(guard.report['prior_boots'])}.txt").write_text(
                str(error), encoding="utf-8")
            if not connection_dropped(str(error)):
                raise
        adb("wait-for-device", timeout=240)
        deadline = time.monotonic() + 360
        while time.monotonic() < deadline:
            try:
                new = adb("shell", "cat", "/proc/sys/kernel/random/boot_id").strip()
                if new and new != old and prop("sys.boot_completed") == "1":
                    break
            except (OSError, ValueError, sp.SubprocessError):
                pass
            time.sleep(2)
        else:
            raise TimeoutError("Android did not return after a new boot")
        guard.begin()
        save()

    root_calls = 0

    def root():
        # Keep the merged, bounded transport recovery; retain each call's
        # actual attempt evidence independently across planned reboots.
        nonlocal root_calls
        root_calls += 1
        with (out / f"adb-root-{root_calls}.txt").open("a", encoding="utf-8") as log:
            restart_adbd(adb, "root", log.write)

    def install_default():
        # This is the documented writable SDK emulator path. Do not change
        # native SELinux policy or any separate device. Standard remount on this
        # writable userdebug image may itself report verity disabled/overlayfs.
        root()
        remount = adb("remount", log="adb-remount.txt")
        if "disable-verity" in remount or "verity is enabled" in remount.lower():
            raise ValueError("Writable AVD remount is unavailable without changing verified boot")
        if "reboot" in remount.lower() and "succeeded" not in remount.lower():
            reboot_and_wait()
            root()
            adb("remount", log="adb-remount-after-reboot.txt")
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp)
            entries = extract(args.component, path)
            adb("shell", "mkdir", REMOTE)
            adb("push", path / "system", REMOTE + "/", timeout=180, log="component-push.txt")
            adb("push", path / "SHA256SUMS", REMOTE + "/SHA256SUMS")
            adb("push", HERE / "app/install-system.sh", REMOTE + "/install-system.sh")
            adb("shell", "sh", REMOTE + "/install-system.sh", timeout=180, log="install-system.txt")
        reboot_and_wait()
        root()
        return entries

    def check_bridge():
        # Check stock-platform health from the first boot, then seal its
        # receipt before any intentional reboot. No crash history is discarded.
        guard.begin()
        save()
        entries = install_default()
        pid = guard.report["start"]["pids"]["zygote64"]
        maps = adb("shell", "cat", f"/proc/{pid}/maps", log="zygote-maps.txt")
        namespace = f"/proc/{pid}/root/"
        sha_output = adb("shell", "sha256sum", *(namespace + p for p in entries),
                         timeout=90, log="zygote-component-sha256.txt")
        hashes = {}
        for line in sha_output.splitlines():
            digest, path = line.split(maxsplit=1)
            if not path.startswith(namespace):
                raise ValueError("Unexpected zygote namespace path")
            hashes[path.removeprefix(namespace)] = digest
        stock = adb("shell", "sha256sum", namespace + STOCK_RUNNER).split()[0]
        formats = {}
        for key in ("arm64_exe", "arm64_dyn"):
            fmt = adb("shell", "cat", f"/proc/sys/fs/binfmt_misc/{key}", log=f"binfmt-{key}.txt")
            interp = re.findall(r"^interpreter (\S+)$", fmt, flags=re.M)
            if len(interp) != 1 or interp[0].lstrip("/") not in {RUNNER, STOCK_RUNNER}:
                raise ValueError(f"Unexpected {key} interpreter: {interp}")
            digest = adb("shell", "sha256sum", namespace + interp[0].lstrip("/")).split()[0]
            formats[key] = {"enabled": fmt.startswith("enabled\n"), "hash": digest}
        labels = adb("shell", "ls", "-Zd", *("/" + p for p in entries), log="system-labels.txt")
        label_match = True
        lines = labels.splitlines()
        for path in entries:
            expected_label = ("system_lib_file" if path.startswith("system/lib64/") else
                              "system_file" if path.startswith("system/bin/") else
                              "system_linker_config_file" if path == "system/etc/ld.config.arm64.txt" else None)
            if expected_label:
                label_match &= any(line.endswith("/" + path) and f":{expected_label}:" in line for line in lines)
        return {
            "property": prop("ro.dalvik.vm.native.bridge"), "isa": prop("ro.dalvik.vm.isa.arm64"),
            "selinux": adb("shell", "getenforce").strip(), "boot_completed": prop("sys.boot_completed"),
            "bridge_mapped": "/libberberis_arm64.so" in maps, "stock_mapped": "/libndk_translation.so" in maps,
            "component_hashes": hashes, "stock_runner_hash": stock, "binfmt": formats,
            "labels": label_match,
        }

    def diagnostics(name):
        # Capture failures immediately; a crash/restart can overwrite the small
        # default logcat ring long before the last independent case finishes.
        for log, command in (
                (f"{name}-crash.txt", ("logcat", "-b", "crash", "-d", "-t", "1500")),
                (f"{name}-events.txt", ("logcat", "-b", "events", "-d", "-t", "1500")),
                (f"{name}-logcat.txt", ("logcat", "-b", "all", "-d", "-t", "2500")),
                (f"{name}-dmesg.txt", ("shell", "dmesg")),
                (f"{name}-meminfo.txt", ("shell", "cat", "/proc/meminfo"))):
            try:
                adb(*command, log=log, timeout=30)
            except (ValueError, OSError, sp.SubprocessError) as error:
                if not (out / log).exists():
                    (out / log).write_text(str(error))

    def stable_service():
        deadline = time.monotonic() + 100
        stable_since = None
        previous = None
        while time.monotonic() < deadline:
            try:
                platform = guard.snapshot()
                identity = (platform["pids"]["zygote64"], platform["pids"]["system_server"])
                ready = (all(re.fullmatch(r"\d+", pid) for pid in identity)
                         and prop("sys.boot_completed") == "1"
                         and adb("shell", "service", "check", "activity").strip().endswith(": found")
                         and adb("shell", "service", "check", "package").strip().endswith(": found"))
                if ready and identity == previous:
                    if time.monotonic() - stable_since >= 3:
                        break
                elif ready:
                    stable_since = time.monotonic()
                    previous = identity
                else:
                    stable_since = previous = None
            except ProcessIdentityError:
                raise  # an unknown platform candidate is not a readiness delay
            except (ValueError, OSError, sp.SubprocessError):
                stable_since = previous = None
            time.sleep(1)
        else:
            raise TimeoutError("system_server/activity/package services did not become stable")
        maps = adb("shell", "cat", f"/proc/{identity[0]}/maps")
        if prop("ro.dalvik.vm.native.bridge") != "libberberis_arm64.so" \
                or "/libberberis_arm64.so" not in maps or "/libndk_translation.so" in maps:
            raise ValueError("Current zygote no longer maps Digitalis")
        return identity


    def measure(entry, call):
        row = report["bridge_setup"] if (args.upstream_suite or args.program_reference) and entry == "bridge:zygote-pr-hash" else results[entry]
        row.update(status="running")
        save()
        try:
            row.update(actual=call(), status="observed")
        except (ValueError, OSError, sp.SubprocessError) as error:
            row.update(status="error", diagnostic=str(error))
        save()
        if row["actual"] != row["expected"] or row["status"] != "observed":
            print(f"{entry}: {row['status']}: {row.get('diagnostic', 'value mismatch')}", flush=True)
            diagnostics(entry.replace(":", "-"))
            return False
        print(f"{entry}: matched", flush=True)
        return True

    def install_app():
        install = adb("install", "-t", args.apk, timeout=120, log="app-install.txt")
        if "Success" not in install:
            raise ValueError(f"APK install failed: {install}")
        return adb("shell", "dumpsys", "package", PACKAGE, log="app-package.txt")

    def start_app():
        before = stable_service()
        info = install_app()
        abi = re.findall(r"^\s*primaryCpuAbi=(\S+)$", info, re.M)
        adb("shell", "am", "start", "-W", "-n", PACKAGE + "/.MainActivity", log="app-start.txt")
        deadline = time.monotonic() + 40
        marker = None
        pid = ""
        while time.monotonic() < deadline:
            try:
                pid = adb("shell", "pidof", PACKAGE).strip()
                if re.fullmatch(r"\d+", pid):
                    log = adb("logcat", "--pid", pid, "-d", "-v", "raw", "-s", "DigitalisProbe:I", "*:S")
                    markers = re.findall(r"^(ready:[^\r\n]+)$", log, re.M)
                    if markers:
                        marker = markers[-1]
                        (out / "app-logcat.txt").write_text(log)
                        break
            except (ValueError, OSError, sp.SubprocessError):
                pass
            time.sleep(1)
        if not re.fullmatch(r"\d+", pid):
            raise ValueError("No ARM64 app process")
        after = stable_service()
        if after != before:
            raise ValueError(f"Android restarted services during Activity launch: {before} -> {after}")
        maps = adb("shell", "cat", f"/proc/{pid}/maps", log="app-maps.txt")
        return {"abi": abi[0] if len(set(abi)) == 1 else abi, "marker": marker,
                "bridge_mapped": "/libberberis_arm64.so" in maps,
                "stock_mapped": "/libndk_translation.so" in maps,
                "native_mapped": "/libprobe.so" in maps}

    def jni_case(name):
        before = stable_service()
        adb("shell", "am", "force-stop", PACKAGE)
        after_stop = stable_service()
        if after_stop != before:
            raise ValueError(f"Android restarted services during force-stop: {before} -> {after_stop}")
        data = adb("shell", "am", "instrument", "-w", "-r", "-e", "case", name,
                   PACKAGE + "/.ProbeInstrumentation", timeout=150, log=f"jni-{name}.txt")
        cases = re.findall(r"^INSTRUMENTATION_RESULT: case=(.*)$", data, re.M)
        values = re.findall(r"^INSTRUMENTATION_RESULT: value64=([A-Za-z0-9+/=]+)$", data, re.M)
        if cases != [name] or len(values) != 1 or not re.search(
                r"^INSTRUMENTATION_CODE: -1$", data, re.M):
            raise ValueError(f"{name}: no successful typed receipt: {data[-2000:]}")
        after = stable_service()
        if after != before:
            raise ValueError(f"Android restarted services during JNI test: {before} -> {after}")
        return base64.b64decode(values[0], validate=True).decode("utf-8")

    def stable_program_platform():
        # After adb unroot, the ordinary shell can still verify the main
        # process tree and property; the root-only bridge maps were checked
        # before switching to shell and the per-boot guard cannot reset.
        identity = guard.snapshot()
        if (prop("ro.dalvik.vm.native.bridge") != "libberberis_arm64.so"
                or identity != guard.report["start"]):
            raise ValueError("Platform/installed bridge changed during NDK program tests")
        return identity

    try:
        if measure("bridge:zygote-pr-hash", check_bridge):
            diagnostics("before-app")
            if args.program_reference:
                try:
                    with (out / "program-unroot.txt").open("a", encoding="utf-8") as log:
                        restart_adbd(adb, "unroot", log.write)
                    stable_program_platform()
                    actual = argv0_fixture.android(
                        args.program_reference / "probe", args.program_reference / "argv0",
                        out / "argv0", serial, adb, stable_program_platform,
                        "/data/local/tmp/digitalis-argv0-ci")
                    for case, value in actual["cases"].items():
                        row = results.get(f"program:exec-argv0-{case}")
                        if row is None:
                            print(f"Pending display name {case}: {'right' if value['passed'] else value['errors']}", flush=True)
                            continue
                        row.update(actual=value["actual"],
                                   status="observed" if value["passed"] else "error",
                                   diagnostic=value["errors"])
                        save()
                except (ValueError, KeyError, OSError, sp.SubprocessError) as error:
                    for row in results.values():
                        if row["status"] == "not-reached":
                            row.update(status="error", diagnostic=str(error))
                    save()
                try:
                    report["d12_program"] = d12_program.run(args.d12_program_artifacts, adb, stable_program_platform)
                except (KeyError, ValueError, OSError, sp.SubprocessError) as error:
                    report["d12_program"] = {"setup": str(error)}
                save()
            elif args.upstream_suite == "resolve":
                try:
                    actual = upstream_check.run_resolve(args.upstream_artifacts, out, adb, stable_program_platform)
                    for key, row in results.items():
                        row.update(actual=actual.get(key), status="observed" if key in actual else "error")
                except (ValueError, OSError, sp.SubprocessError) as error:
                    for row in results.values():
                        row.update(status="error", diagnostic=str(error))
                    diagnostics("resolve-failed")
                save()
            elif args.upstream_suite:
                try:
                    rows = upstream_check.run(
                        args.upstream_artifacts, out, args.upstream_suite, adb,
                        stable_program_platform if args.upstream_suite == "ndk" else stable_service,
                        diagnostics)
                    actual = upstream_check.measurements(args.upstream_suite, rows)
                    if actual.keys() != results.keys():
                        raise ValueError("Incomplete upstream result set")
                    for key, row in results.items():
                        row.update(actual=actual[key], status="observed")
                except (ValueError, KeyError, OSError, sp.SubprocessError) as error:
                    for row in results.values():
                        row.update(status="error", diagnostic=str(error))
                    diagnostics("upstream-failed")
                if args.upstream_suite == "ndk":
                    try:
                        report["d12_ndk"] = d12_ndk.run(args.upstream_artifacts, out, adb, stable_program_platform)
                    except (KeyError, ValueError, OSError, sp.SubprocessError) as error:
                        report["d12_ndk"] = {"setup": str(error)}
                save()
            else:
                # Even if activity launch fails, try every independent instrumentation
                # invocation. Each is a fresh app process, and records its own crash.
                measure("app:apk-arm64", start_app)
                for name in JNIVALS:
                    measure(f"jni:{name}", lambda name=name: jni_case(name))
                # The coverage summary reads these again from the raw output of
                # each case (d12_receipts.py).
                rows = report["d12_candidates"] = {}
                try:
                    # The window case needs a display that is on.
                    adb("shell", "input", "keyevent", "KEYCODE_WAKEUP")
                except (ValueError, OSError, sp.SubprocessError) as error:
                    print(f"D12 wake-up key: {error}", flush=True)
                for name in (*d12_oracle.VALUES, *d12_oracle.MUTANTS):
                    try:
                        rows[name] = {"actual": jni_case("d12-" + name)}
                    except (ValueError, OSError, sp.SubprocessError) as error:
                        log = out / f"jni-d12-{name}.txt"
                        failed = d12_oracle.failed_result(
                            log.read_text(encoding="utf-8"), name) if log.is_file() else None
                        rows[name] = {"failed": failed} if failed else {"error": str(error)}
                        diagnostics("d12-" + name)
                    save()
        else:
            # Never treat values produced via the stock bridge as Digitalis results.
            for key, row in results.items():
                if row["status"] == "not-reached":
                    row.update(status="blocked", diagnostic="default bridge identity did not verify")
            save()
        try:
            adb("logcat", "-d", "-t", 500, log="app-final-logcat.txt")
        except (ValueError, OSError, sp.SubprocessError):
            pass
    finally:
        guard.finish()
        save()
    if guard.report["status"] != "passed":
        raise SystemExit(f"Platform environment failed: {guard.report['errors']}")
    known, _ = d12_known.load()
    if args.program_reference:
        d12 = d12_program.problems(report.get("d12_program", {}), known)
    elif args.upstream_suite == "ndk":
        d12 = d12_ndk.problems(report.get("d12_ndk", {}), known)
    elif not args.upstream_suite:
        d12 = d12_oracle.problems(report.get("d12_candidates", {}), known)
    else:
        d12 = []
    if d12:
        raise SystemExit("D12 cases are not as expected:\n" + "\n".join(d12))
    if any(row["status"] != "observed" or row["actual"] != row["expected"] for row in results.values()):
        raise SystemExit("One or more Android app receipts failed; all available cases were recorded")


if __name__ == "__main__":
    main()

