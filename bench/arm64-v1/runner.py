"""Manage only a disposable, empty ModAVD root. Never target the source instance."""

import hashlib
import json
import os
import platform
import re
import shutil
import socket
import subprocess
import sys
import time
from datetime import datetime
from pathlib import Path
from types import SimpleNamespace

import packages
from accuracy import check
from cpu import workloads
from cpu.workloads import require
from limits import CONFIG, KNOWN_GOOGLE, KNOWN_RUNNERS

WIN = os.name == "nt"
EXT = ".exe" if WIN else ""
IMAGE = Path("system-images/android-37.0/google_apis_playstore/x86_64")
ENGINE = Path("emulator/engine-next")
ADB_RUNNER = "/system/bin/ndk_translation_program_runner_binfmt_misc_arm64"
PROFILE = "ARM64 CPU v1"
NBOOT = 3
SETTLE = 10


class OldComponent(ValueError):
    """An update pending a second cold boot. Never measure this boot."""


def time_iso():
    return datetime.now().astimezone().isoformat(timespec="seconds")


def log(message):
    print(f"[{time_iso()}] {message}", flush=True)


def write(path, data):
    with path.open("x", encoding="utf-8", newline="\n") as out:
        json.dump(data, out, indent=2, ensure_ascii=False, allow_nan=False)
        out.write("\n")


def props(path):
    return {
        s.partition("=")[0].strip(): s.partition("=")[2].strip()
        for s in path.read_text(encoding="utf-8-sig").splitlines()
        if "=" in s and not s.startswith("#")
    }


def plan(keys):
    """One pass with old/new interleaved, its reverse, then a middle rotation."""
    rest = list(keys)
    require(
        len(rest) > 1 and rest[0] == "google" and len(rest) == len(set(rest)),
        "Google and at least one distinct alternative are needed",
    )
    rest.pop(0)
    first = ["google"]
    while rest:
        first.append(rest.pop())
        if rest:
            first.append(rest.pop(0))
    mid = len(first) // 2
    return [first, first[::-1], first[mid:] + first[:mid]]


def port_free(port):
    with socket.socket() as sock:
        sock.setsockopt(
            socket.SOL_SOCKET, socket.SO_REUSEADDR if not WIN else socket.SO_EXCLUSIVEADDRUSE, 1
        )
        try:
            sock.bind(("127.0.0.1", port))
            sock.listen(1)
        except OSError:
            return False
    return True


def select_base():
    for n in range(42100, 48901, 100):
        if all(port_free(n + i) for i in (0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 49, 50)):
            return n
    raise ValueError("No free private port block")


def wait_down(base):
    for _ in range(90):
        if all(port_free(base + i) for i in (0, 1, 2)):
            return
        time.sleep(1)
    raise RuntimeError("The test instance did not release its ports")


def read_optional(file):
    path = Path(file)
    try:
        return path.read_text().strip() if path.is_file() else ""
    except OSError:
        return ""


def hardware(directory):
    """Only capture machine characteristics. Exclude host names, serials, paths and logs."""
    p = props(directory / "sdk" / ENGINE / "source.properties").get("Pkg.Path", "").split(";")[-1]
    extra = {"next_build": p if p.isdecimal() else "", "l3_mib": [], "gpu": [], "hypervisor": ""}
    if sys.platform.startswith("linux"):
        layout = {}
        for i in os.sched_getaffinity(0):
            root = Path(f"/sys/devices/system/cpu/cpu{i}/cache/index3")
            size = read_optional(root / "size")
            cpus = read_optional(root / "shared_cpu_list")
            if cpus and re.fullmatch(r"\d+K", size):
                layout[cpus] = int(size[:-1]) / 1024
        extra["l3_mib"] = [layout[k] for k in sorted(layout)]
    smi = shutil.which("nvidia-smi")
    if smi:
        try:
            gpu = subprocess.check_output(
                [smi, "--query-gpu=name,driver_version", "--format=csv,noheader"],
                timeout=6,
                stderr=subprocess.DEVNULL,
                encoding="utf-8",
            )
            extra["gpu"] = [
                s.strip() for s in gpu.splitlines() if re.fullmatch(r"[\w .(),+-]{1,140}", s)
            ]
        except (OSError, subprocess.SubprocessError):
            pass
    for f in sorted((directory / "logs").glob("mas_0-*.log")):
        with f.open("rb") as stream:
            top = stream.read(256 * 1024)
        if b"Hypervisor detected: KVM" in top:
            extra["hypervisor"] = "KVM"
            break
        if b"Hypervisor detected: Microsoft Hyper-V" in top:
            extra["hypervisor"] = "Hyper-V"
            break
    return extra


def host():
    info = dict(date=time_iso(), python=platform.python_version(), logical_cpu=os.cpu_count())
    if sys.platform.startswith("linux"):
        c = Path("/proc/cpuinfo").read_text().split("\n\n")[0]
        info["cpu"] = re.search(r"^model name\s*:\s*(.+)", c, re.M)[1].strip()
        info["ram"] = round(os.sysconf("SC_PAGE_SIZE") * os.sysconf("SC_PHYS_PAGES") / 2**30, 2)
        info["os"] = platform.freedesktop_os_release()["PRETTY_NAME"] + " " + platform.release()
        allowed = sorted(os.sched_getaffinity(0))
        info["affinity"] = ",".join(map(str, allowed))
        syscpu = Path(f"/sys/devices/system/cpu/cpu{allowed[0]}")
        info["power"] = " / ".join(
            filter(
                None,
                [
                    read_optional(syscpu / "cpufreq" / x)
                    for x in ("scaling_driver", "scaling_governor", "energy_performance_preference")
                ],
            )
        )
        info["l3"] = sorted(
            set(
                read_optional(f"/sys/devices/system/cpu/cpu{i}/cache/index3/shared_cpu_list")
                for i in allowed
            )
        )
        info["microcode"] = read_optional(syscpu / "microcode/version")
    elif WIN:
        import ctypes
        import winreg

        with winreg.OpenKey(
            winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DESCRIPTION\System\CentralProcessor\0"
        ) as key:
            info["cpu"] = winreg.QueryValueEx(key, "ProcessorNameString")[0].strip()
        amt = ctypes.c_ulonglong()
        info["ram"] = (
            round(amt.value / 2**20, 2)
            if ctypes.windll.kernel32.GetPhysicallyInstalledSystemMemory(ctypes.byref(amt))
            else None
        )
        info["os"] = "Windows " + platform.version()
        info["affinity"] = "OS"
        current, system = ctypes.c_size_t(), ctypes.c_size_t()
        kernel = ctypes.windll.kernel32
        if kernel.GetProcessAffinityMask(
            ctypes.c_void_p(-1), ctypes.byref(current), ctypes.byref(system)
        ):
            info["affinity"] = ",".join(
                str(i) for i in range(current.value.bit_length()) if current.value & (1 << i)
            )
        info["power"] = "OS"
        try:
            policy = subprocess.check_output(
                ["powercfg.exe", "/getactivescheme"], stderr=subprocess.DEVNULL, timeout=10
            )
            match = re.search(rb"[0-9a-fA-F]{8}-[0-9a-fA-F-]{27}", policy)
            if match:
                info["power"] = {
                    "381b4222": "Balanced",
                    "8c5e7fda": "High performance",
                    "a1841308": "Power saver",
                    "e9a42b02": "Ultimate performance",
                }.get(match[0][:8].decode().lower(), "Custom")
        except (OSError, subprocess.SubprocessError):
            pass
    else:
        raise ValueError("An x86-64 Linux or Windows host is required")
    return info


def copy_tree(source, dest):
    require(not dest.exists(), "Destination already exists")
    dest.parent.mkdir(parents=True, exist_ok=True)
    if sys.platform.startswith("linux"):
        subprocess.run(["cp", "-aL", "--reflink=auto", "--", source, dest], check=True)
    else:
        shutil.copytree(source, dest)


def find_cli(source):
    # A case-insensitive lookup in the Windows root would find the ModAVD.exe GUI.
    candidates = ["tools/modavd.exe"] if WIN else ["modavd", "tools/modavd"]
    cli = next((source / name for name in candidates if (source / name).is_file()), None)
    require(cli is not None, "Missing ModAVD CLI: " + candidates[0])
    return cli


class Lab:
    def __init__(self, work, logs, base):
        self.directory = work.resolve()
        self.base = base
        self.logs = logs
        self.logs.mkdir(parents=True, exist_ok=True)
        self.sdk = self.directory / "sdk"
        self.engine = self.sdk / ENGINE
        self.component = self.engine / "digitalis"
        self.avd = self.directory / "avd/mas_0.avd"
        self.manager = self.directory / ("tools/modavd.exe" if WIN else "modavd")
        self.adb_bin = self.sdk / "platform-tools" / ("adb" + EXT)
        self.serial = f"127.0.0.1:{base + 1}"
        self.port = base + 49
        self.env = dict(os.environ)
        for k in (
            "ANDROID_SERIAL",
            "ADB_SERVER_SOCKET",
            "ANDROID_ADB_SERVER_PORT",
            "ANDROID_AVD_HOME",
            "ANDROID_SDK_ROOT",
            "ANDROID_HOME",
            "ANDROID_EMULATOR_HOME",
            "ANDROID_USER_HOME",
            "MODAVD_ROOT",
        ):
            self.env.pop(k, None)
        self.env.update(
            ANDROID_HOME=str(self.sdk),
            ANDROID_SDK_ROOT=str(self.sdk),
            ANDROID_ADB_SERVER_PORT=str(self.port),
            ANDROID_AVD_HOME=str(self.directory / "avd"),
        )
        self.state = self.directory / "mas-avd.json"
        self.created = False

    def cli(self, name, *args, timeout=420):
        self.guard()
        logname = self.logs / (name + ".log")
        with logname.open("ab") as out:
            proc = subprocess.run(
                [self.manager, "--root", self.directory, *args],
                cwd=self.directory,
                env=self.env,
                stdout=out,
                stderr=subprocess.STDOUT,
                timeout=timeout,
            )
        if proc.returncode:
            raise RuntimeError(f"ModAVD failed ({proc.returncode}). See {logname}")

    def guard(self):
        info = json.loads(self.state.read_bytes())
        require(
            self.created
            and info.get("scriptAdbServerPort") == self.port
            and info.get("portBase") == self.base
            and info.get("adbServerPort") == self.base + 50
            and not info.get("shareDefaultAdbServer", False)
            and not info.get("sdkRoot")
            and set(info.get("instances", {})) <= {"0"},
            "Unexpected AVD root, refusing to modify",
        )

    def stage(self, source, sdk):
        require(platform.machine().lower() in ("amd64", "x86_64"), "x86-64 host required")
        require(
            (sdk / IMAGE / "system.img").is_file() and (sdk / ENGINE).is_dir(),
            "Need an Android 17 Google Play API 37 x86-64 SDK and Next engine",
        )
        self.directory.mkdir(mode=0o700, parents=True, exist_ok=False)
        require(not self.directory.is_relative_to(sdk.resolve()), "Choose --out outside the source SDK")
        self.manager.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(find_cli(source), self.manager)
        for sub in [Path("emulator"), Path("platform-tools"), IMAGE]:
            copy_tree(sdk / sub, self.sdk / sub)
        if self.component.exists():
            self.component.rename(self.directory / "unused-component")
        if not WIN and (self.engine / "emulator.stock").is_file():
            with (self.engine / "emulator").open("rb") as f:
                if f.read(2) == b"#!":
                    shutil.copy2(self.engine / "emulator.stock", self.directory / "stock-copy")
            stock = self.directory / "stock-copy"
            if stock.exists():
                os.replace(stock, self.engine / "emulator")
        ksu = self.engine / "kernelsu"
        if not ksu.is_dir() and (source / "ui/flutter/data/engine-next/kernelsu").is_dir():
            copy_tree(source / "ui/flutter/data/engine-next/kernelsu", ksu)
        require(ksu.is_dir(), "The isolated Next SDK needs the KernelSU guest component for Digitalis")
        cfg = dict(
            scriptAdbServerPort=self.port,
            adbServerPort=self.base + 50,
            shareDefaultAdbServer=False,
            portBase=self.base,
            instances={},
        )
        write(self.state, cfg)
        self.created = True
        meta = host()
        manifest = source / "modavd-manifest.json"
        version = json.loads(manifest.read_bytes()).get("version", "") if manifest.exists() else ""
        meta.update(
            manager=version if re.fullmatch("[.0-9a-zA-Z_-]{1,32}", version) else "CLI",
            cli_sha256=packages.sha(self.manager),
            emulator=props(self.engine / "source.properties")["Pkg.Revision"],
            sdk=props(self.sdk / "emulator/source.properties")["Pkg.Revision"],
            tools=props(self.sdk / "platform-tools/source.properties")["Pkg.Revision"],
            image=props(self.sdk / IMAGE / "source.properties")["Pkg.Revision"],
            engine_sha256=packages.sha(self.engine / "bin" / ("qemu-system-x86_64" + EXT)),
            image_sha256=packages.sha(self.sdk / IMAGE / "system.img"),
        )
        return meta

    def create(self):
        self.cli(
            "create",
            "create",
            "--engine",
            "next",
            "--index",
            "0",
            "--cpu",
            "4",
            "--memory",
            "4G",
            "--data-gb",
            "16",
            "--resolution",
            "720",
            "--fps",
            "60",
            *(["--no-bridge"] if WIN else []),
            timeout=1300,
        )
        wait_down(self.base)
        self.guard()
        require(
            json.loads(self.state.read_bytes())["instances"]["0"]["initialized"],
            "AVD initialization failed",
        )
        config = props(self.avd / "config.ini")
        require(
            all(config.get(k) == v for k, v in CONFIG.items()), "Unexpected guest CPU, RAM or display"
        )
        self.config = {**CONFIG, "hw.gpu.mode": config.get("hw.gpu.mode", "auto")}
        self.template = (self.avd / "modavd.toml").read_text(encoding="utf-8-sig")

    def configure(self, key, components, reference):
        self.guard()
        wait_down(self.base)
        if self.component.exists():
            require(
                not self.component.is_symlink() and (self.component / "SHA256SUMS").is_file(),
                "Bad test component",
            )
            old = self.directory / "last-component"
            if old.exists():
                shutil.rmtree(old)
            self.component.rename(old)
        if key != "google":
            copy_tree(components / key, self.component)
            packages.inspect(self.component, reference["manifest"])
        setting = "google" if key == "google" else "digitalis"
        s = re.sub(r"(?m)^\s*next_(?:translator|kernelsu)\s*=.*$", "", self.template)
        require(s.count("[guest]\n") == 1, "Unknown modavd.toml format")
        s = s.replace("[guest]\n", f'[guest]\nnext_translator = "{setting}"\nnext_kernelsu = "on"\n')
        (self.avd / "modavd.toml").write_text(s, encoding="utf-8")

    def adb(self, *args, device=True, timeout=240):
        cmd = [self.adb_bin, "-H", "127.0.0.1", "-P", str(self.port)]
        if device:
            cmd += ["-s", self.serial]
        return subprocess.check_output(
            [*cmd, *args],
            env=self.env,
            cwd=self.directory,
            encoding="utf-8",
            stderr=subprocess.PIPE,
            timeout=timeout,
        ).strip()

    def connect(self):
        # -H means a remote ADB server, even for a loopback address. Start this
        # server explicitly on the local private port before selecting it.
        subprocess.run(
            [self.adb_bin, "-P", str(self.port), "start-server"],
            check=True,
            cwd=self.directory,
            env=self.env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=30,
        )
        for _ in range(20):
            try:
                self.adb("connect", self.serial, device=False, timeout=8)
                if self.adb("shell", "getprop", "sys.boot_completed", timeout=8) == "1":
                    return
            except (OSError, subprocess.SubprocessError):
                pass
            time.sleep(1)
        raise RuntimeError("Could not connect to the dedicated test AVD")

    def snapshot(self, key, ref):
        def shell(cmd):
            return self.adb("shell", cmd)

        def prop(name):
            return shell("getprop " + name)

        def digest(path):
            h = shell("sha256sum " + path).split()[0]
            require(packages.SHA.fullmatch(h), "Bad guest SHA-256")
            return h

        bridge = prop("ro.dalvik.vm.native.bridge")
        google = key == "google"
        expected = "libndk_translation.so" if google else "libberberis_arm64.so"
        require(
            bridge in ("libndk_translation.so", "libberberis_arm64.so")
            and prop("ro.build.version.sdk") == "37"
            and prop("ro.product.cpu.abi") == "x86_64"
            and "arm64-v8a" in prop("ro.product.cpu.abilist64").split(","),
            f"Wrong Android image or bridge for {key}: {bridge}",
        )
        bridge_sha = digest("/system/lib64/" + bridge)
        runner = digest(ADB_RUNNER)
        build = prop("ro.build.version.incremental")
        if bridge == "libberberis_arm64.so" and (google or bridge_sha != ref["bridge"]):
            old = self.directory / "last-component"
            if (old / "SHA256SUMS").is_file():
                old_info = packages.inspect(old)
                if bridge_sha == old_info["bridge"] and runner == old_info["runner"]:
                    raise OldComponent("Previous Digitalis still active")
        if not google and bridge == "libndk_translation.so" and bridge_sha == KNOWN_GOOGLE.get(build):
            raise OldComponent("Google still active")
        require(bridge == expected, f"Wrong bridge for {key}: {bridge}")
        if google:
            require(
                bridge_sha == KNOWN_GOOGLE.get(build, bridge_sha)
                and runner == KNOWN_RUNNERS.get(build, runner),
                "Unexpected stock translator for this build",
            )
        else:
            require(
                bridge_sha == ref["bridge"] and runner == ref["runner"],
                f"Installed files differ for {key}",
            )
        flags = sorted(set(shell('grep -m1 "^flags" /proc/cpuinfo').split(":", 1)[1].split()))
        online = shell("cat /sys/devices/system/cpu/online")
        require(online == "0-3", "Guest does not have four active vCPUs")
        boot = shell("cat /proc/sys/kernel/random/boot_id")
        require(re.fullmatch("[a-fA-F0-9-]{36}", boot), "Boot ID unavailable")
        return dict(
            boot=hashlib.sha256(boot.encode()).hexdigest(),
            bridge=bridge,
            bridge_sha256=bridge_sha,
            runner=runner,
            build=build,
            fingerprint=prop("ro.build.fingerprint"),
            kernel=shell("uname -r"),
            flags=prop("berberis.flags"),
            ro_flags=prop("ro.berberis.flags"),
            features=flags,
            online=online,
            size=shell("wm size"),
            density=shell("wm density"),
            config=self.config,
        )

    def stop(self, label):
        try:
            self.adb("shell", "sync", timeout=20)
        except (OSError, subprocess.SubprocessError):
            pass
        self.cli(label + "-stop", "stop", "0", timeout=160)
        wait_down(self.base)

    def shutdown_servers(self):
        self.guard()
        for port in [self.port, self.base + 50]:
            if not port_free(port):
                subprocess.run(
                    [self.adb_bin, "-H", "127.0.0.1", "-P", str(port), "kill-server"],
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                    env=self.env,
                    timeout=20,
                )

    def collect(self, key, leg, components, ref, dest):
        label = f"{leg + 1:02d}-{key}"
        log(f"{label}  冷启动")
        self.configure(key, components, ref)
        skipped = 0
        try:
            for attempt in range(2):
                start = time_iso()
                self.cli(label + "-start", "start", "0", "--headless", "--no-bridge", "--timeout", "360")
                self.connect()
                time.sleep(SETTLE)
                try:
                    meta = self.snapshot(key, ref)
                    break
                except OldComponent:
                    if attempt:
                        raise
                    skipped += 1
                    log(f"{label}  仍为上一组件，跳过本次启动，再次冷启动核验")
                    self.stop(label + "-previous")
            log(f"{label}  {meta['bridge_sha256'][:12]} 校验通过，运行 CPU 和 CoreMark")
            cpu = workloads.measure(self.adb, key == "google", "fma" in meta["features"], leg)
            cpu.update(
                meta=meta,
                version=key,
                leg=leg,
                start=start,
                end=time_iso(),
                profile=PROFILE,
                skipped_boots=skipped,
            )
            write(dest / (label + ".cpu.json"), cpu)
            accuracy = check.capture(
                SimpleNamespace(
                    adb=str(self.adb_bin),
                    P=self.port,
                    s=self.serial,
                    bridge_sha256=meta["bridge_sha256"],
                    out=dest / (label + ".acc.json"),
                )
            )
            require(self.snapshot(key, ref) == meta, "Guest changed during collection")
            log(
                f"{label}  CoreMark {cpu['coremark'][0]['ips']:.1f}，校验差异 {len(cpu['failures'])}，"
                f"主套件 {accuracy['suite']['exact']} / 768000，FMA {accuracy['fma']['exact']} / 65536"
            )
        finally:
            self.stop(label)
        return meta
