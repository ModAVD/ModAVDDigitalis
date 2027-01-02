#!/usr/bin/env python3
"""Capture the fixed ARM64 tests on one dedicated device or recheck a capture offline."""

import argparse
import hashlib
import json
import lzma
import re
import subprocess
import tempfile
from pathlib import Path

if __package__:
    from .stream import decompress
else:
    from stream import decompress

ROOT = Path(__file__).resolve().parent
DATA = ROOT / "data"
PINS = json.loads((DATA / "pins.json").read_bytes())
COUNTS = {"suite": 768000, "fma": 65536}
SLICES = {"int": (0, 194560), "typical": (194560, 309248), "special": (309248, 768000)}


def sha(data):
    return hashlib.sha256(data).hexdigest()


def reference(name):
    pin = PINS["reference"][name]
    buf = decompress(DATA / f"{name}-qemu.bin.xz", name, COUNTS[name])
    if sha(buf) != pin["sha256"] or len(buf) != COUNTS[name] * 20:
        raise ValueError("invalid reference for " + name)
    return buf


def compare(name, data):
    ref = reference(name)
    if len(data) != len(ref):
        raise ValueError(f"{name}: expected {len(ref)} bytes, got {len(data)}")

    def count(start, end):
        value = exact = 0
        for i in range(20 * start, 20 * end, 20):
            if data[i : i + 20] == ref[i : i + 20]:
                value += 1
                exact += 1
            elif data[i : i + 16] == ref[i : i + 16]:
                value += 1
        return dict(total=end - start, value=value, exact=exact)

    if name == "suite":
        detail = {k: count(*s) for k, s in SLICES.items()}
        row = {k: sum(v[k] for v in detail.values()) for k in ["total", "value", "exact"]}
        row["groups"] = detail
    else:
        row = count(0, COUNTS[name])
    row.update(
        sha256=sha(data), reference_sha256=sha(ref), program_sha256=PINS["reference"][name]["android"]
    )
    return row


def capture(opts):
    cmd = [opts.adb, "-H", "127.0.0.1", "-P", str(opts.P), "-s", opts.s]

    def adb(*args):
        return subprocess.check_output([*cmd, *args], encoding="utf-8", timeout=120).strip()

    def shell(*args):
        return adb("shell", *args)

    def getprop(key):
        return shell("getprop", key)

    bridge = getprop("ro.dalvik.vm.native.bridge")
    if (
        bridge not in ("libberberis_arm64.so", "libndk_translation.so")
        or getprop("ro.build.version.sdk") != "37"
        or getprop("ro.product.cpu.abi") != "x86_64"
    ):
        raise ValueError("expected Android 37 x86_64 with Google or Digitalis")
    digest = shell("sha256sum", "/system/lib64/" + bridge).split()[0]
    if not re.fullmatch("[a-f0-9]{64}", digest) or (opts.bridge_sha256 and opts.bridge_sha256 != digest):
        raise ValueError("missing or unexpected bridge digest")
    result = dict(
        bridge=bridge,
        bridge_sha256=digest,
        fingerprint=getprop("ro.build.fingerprint"),
        qemu=PINS["version"],
        flags=getprop("berberis.flags"),
        ro_flags=getprop("ro.berberis.flags"),
    )
    files = {}
    for name in COUNTS:
        file = ROOT / "bin" / name
        if sha(file.read_bytes()) != PINS["reference"][name]["android"]:
            raise ValueError(f"{name}: unexpected binary")
        files[name] = file

    tmp = shell("mktemp", "-d", "/data/local/tmp/accuracy.XXXXXX")
    if not re.fullmatch(r"/data/local/tmp/accuracy\.[A-Za-z0-9]{6}", tmp):
        raise ValueError("invalid remote temp directory")
    raw = {}
    try:
        adb("push", *files.values(), tmp + "/")
        with tempfile.TemporaryDirectory() as local:
            for name in COUNTS:
                program = tmp + "/" + name
                if shell("sha256sum", program).split()[0] != PINS["reference"][name]["android"]:
                    raise ValueError(f"{name}: push verification failed")
                shell("chmod", "700", program)
                # fma exits 1 if a sticky flag or an inactive lane fails its own check.
                status = shell(f"{program} >{tmp}/output; echo $?")
                if status != "0" and not (name == "fma" and status == "1"):
                    raise ValueError(f"{name} failed, exit status {status}")
                dest = Path(local) / name
                adb("pull", tmp + "/output", dest)
                buf = dest.read_bytes()
                if shell("sha256sum", tmp + "/output").split()[0] != sha(buf):
                    raise ValueError(f"{name}: failed pull verification")
                raw[name] = buf
                result[name] = compare(name, buf)
                result[name]["exit_code"] = int(status)
    finally:
        shell("rm", "-f", tmp + "/output", *[tmp + "/" + n for n in COUNTS])
        shell("rmdir", tmp)

    for name, buf in raw.items():
        with lzma.open(rawfile(opts.out, name), "xb", preset=1) as f:
            f.write(buf)
    with opts.out.open("x", encoding="utf-8") as f:
        json.dump(result, f, indent=2)
        f.write("\n")
    return result


def rawfile(report, name):
    return report.with_suffix(f".{name}.bin.xz")


def verify(report):
    result = json.loads(report.read_bytes())
    for name in COUNTS:
        buf = decompress(rawfile(report, name), name, COUNTS[name])
        recalc = compare(name, buf)
        if any(result[name][k] != v for k, v in recalc.items()):
            raise ValueError(f"{report}: inconsistent {name} output")
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--adb", default="adb")
    parser.add_argument("-P", type=int)
    parser.add_argument("-s")
    parser.add_argument("--bridge-sha256", help="expected installed library SHA-256")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--out", type=Path)
    mode.add_argument("--verify", type=Path, nargs="+")
    opts = parser.parse_args()
    if opts.verify:
        for report in opts.verify:
            verify(report)
            print(f"{report.name}: verified")
        return
    if (
        not opts.P
        or not 1024 <= opts.P <= 65535
        or opts.P == 5037
        or not re.fullmatch(r"(?:emulator-|127\.0\.0\.1:)[0-9]{4,5}", opts.s or "")
    ):
        parser.error("a private ADB port and local emulator serial are required")
    opts.out.parent.mkdir(parents=True, exist_ok=True)
    if any(p.exists() for p in [opts.out, *[rawfile(opts.out, n) for n in COUNTS]]):
        parser.error("choose a new output name")
    print(json.dumps(capture(opts)))


if __name__ == "__main__":
    main()
