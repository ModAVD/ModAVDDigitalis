# SPDX-License-Identifier: Apache-2.0
"""Install only the owned ordinary ARM ELF re-exec fixture on hosted CI."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys

HERE = Path(__file__).resolve().parent
REGISTRY = Path("/proc/sys/fs/binfmt_misc")
NAME = "arm64_exe"
MODES = ("interpret-only", "lite-translate-or-interpret", "two-gear")


def require_host():
    if (os.environ.get("GITHUB_ACTIONS") != "true" or
            os.environ.get("RUNNER_OS") != "Linux" or os.uname().machine != "x86_64"):
        raise ValueError("This fixture is only for the disposable hosted Linux x64 CI runner")


def decode_bytes(encoded):
    # The pinned product line mixes literal printable ASCII and \xNN tokens.
    # Reject every other escape or byte; ':' remains a field delimiter.
    decoded = bytearray()
    position = 0
    while position < len(encoded):
        value = encoded[position]
        if value == ord("\\"):
            escaped = re.match(rb"\\x([0-9a-fA-F]{2})", encoded[position:])
            if escaped is None:
                raise ValueError("Invalid pinned ARM ELF registration bytes")
            decoded.append(int(escaped.group(1), 16))
            position += 4
        elif 0x20 <= value <= 0x7e and value != ord(":"):
            decoded.append(value)
            position += 1
        else:
            raise ValueError("Invalid pinned ARM ELF registration bytes")
    if not decoded:
        raise ValueError("Invalid pinned ARM ELF registration bytes")
    return bytes(decoded)


def original_rule(root):
    original = (root / "inventory" / "binfmt-arm64-exe").read_bytes().rstrip(b"\r\n")
    fields = original.split(b":")
    if (len(fields) != 8 or fields[:4] != [b"", b"arm64_exe", b"M", b""] or
            fields[6] != b"/system/bin/berberis_program_runner_binfmt_misc_arm64" or
            fields[7] != b"P"):
        raise ValueError("Unexpected product ARM ELF binfmt definition; do not broaden it")
    magic = decode_bytes(fields[4])
    mask = decode_bytes(fields[5]) if fields[5] else b"\xff" * len(magic)
    if len(mask) != len(magic):
        raise ValueError("Pinned magic and mask sizes differ")
    return fields, magic, mask


def registry_matches(path, launcher, magic=None, mask=None):
    raw = path.read_text(encoding="ascii")
    fields = {}
    for line in raw.splitlines():
        key, sep, value = line.partition(" ")
        if sep:
            fields[key.rstrip(":")] = value.strip()
    if fields.get("interpreter") != str(launcher):
        raise ValueError("ARM ELF registration interpreter is not this fixture")
    if magic is not None:
        if (not raw.startswith("enabled\n") or fields.get("flags") != "P" or
                fields.get("offset") != "0" or fields.get("magic") != magic.hex() or
                fields.get("mask", "ff" * len(magic)) != mask.hex()):
            raise ValueError("ARM ELF registration differs from the pinned flags/offset/magic/mask")
    return raw


def remove_owned(state, receipt):
    # No existing registration may be replaced or removed. Stop if the
    # actual interpreter does not match the recorded unique fixture path.
    marker = state / "owned.json"
    if marker.is_file():
        info = json.loads(marker.read_text(encoding="utf-8"))
        launcher = (state / "launcher").resolve()
        if info != {"name": NAME, "interpreter": str(launcher)}:
            raise ValueError("Unrecognized fixture registration receipt")
        path = REGISTRY / NAME
        if path.exists():
            registry_matches(path, launcher)
            subprocess.run(["sudo", "-n", "tee", str(path)], input=b"-1",
                           stdout=subprocess.DEVNULL, check=True)
            if path.exists():
                raise ValueError("Owned ARM ELF registration not removed")
        with receipt.open("a", encoding="utf-8") as out:
            out.write("\nOwned arm64_exe registration absent/removed.\n")
        marker.unlink()
    mounted = state / "mounted-by-fixture"
    if mounted.is_file():
        # If this disposable runner initially lacked the standard binfmt_misc
        # mount, restore its state only when no other entry has appeared.
        if REGISTRY.is_mount():
            if {p.name for p in REGISTRY.iterdir()} - {"register", "status"}:
                raise ValueError("Do not unmount a binfmt registry with other entries")
            subprocess.run(["sudo", "-n", "umount", str(REGISTRY)], check=True)
        mounted.unlink()
        with receipt.open("a", encoding="utf-8") as out:
            out.write("Fixture-created standard binfmt_misc mount removed.\n")

def compile_launcher(runner, work, libs, mode, launcher):
    # Shared strict hosted compiler command. This function only builds the
    # native test adapter; it never runs the adapter or registers an interpreter.
    # No shell is used as interpreter, since it adds to an originally empty env.
    macros = {"B6_RUNNER": str(runner), "B6_WORK": str(work),
              "B6_MODE_ENV": "BERBERIS_MODE=" + mode,
              "B6_LIBS_ENV": "LD_LIBRARY_PATH=" + str(libs)}
    subprocess.run(["cc", "-O2", "-Wall", "-Wextra", "-Werror",
                    *[f"-D{k}={json.dumps(v)}" for k, v in macros.items()],
                    str(HERE / "binfmt-launch.c"), "-o", str(launcher)], check=True)


def compile_only(output):
    # The same compiler and macro quoting as setup, but only dummy fixture
    # paths are compiled. No runtime files, registry, mount or execution.
    root = output.parent / "arm64-host-runner"
    compile_launcher(root / "bin" / "modavd_programs_binfmt_runner_arm64",
                     output.parent / "reference/work", root / "lib64",
                     MODES[0], output)



def setup(root, work, state, mode, receipt):
    if (REGISTRY / NAME).exists():
        raise ValueError("Linux ARM ELF registration is already occupied")
    fields, magic, mask = original_rule(root)
    runner = root / "bin" / "modavd_programs_binfmt_runner_arm64"
    libs = root / "lib64"
    if not runner.is_file() or not libs.is_dir() or not work.is_dir():
        raise ValueError("Test runner artifact or owned work directory missing")
    state.mkdir(parents=True, exist_ok=False)
    launcher = (state / "launcher").resolve()
    compile_launcher(runner, work, libs, mode, launcher)
    name = str(launcher).encode("ascii")
    if b":" in name or b"\n" in name:
        raise ValueError("Invalid hosted fixture interpreter path")
    # Keep the actual product bytes including the preserve-argv0 flag.
    fields[6] = name
    registration = b":".join(fields)
    info = {"name": NAME, "interpreter": str(launcher)}
    (state / "owned.json").write_text(json.dumps(info), encoding="utf-8")
    try:
        if not (REGISTRY / "register").is_file():
            if not REGISTRY.is_dir() or REGISTRY.is_mount():
                raise ValueError("Linux binfmt registration is unavailable")
            subprocess.run(["sudo", "-n", "mount", "-t", "binfmt_misc", "none", str(REGISTRY)], check=True)
            (state / "mounted-by-fixture").write_text("mounted here\n", encoding="ascii")
        if not (REGISTRY / "register").is_file():
            raise ValueError("Linux binfmt registration is unavailable")
        # Recheck absence immediately before writing our exact one entry.
        if (REGISTRY / NAME).exists():
            raise ValueError("ARM ELF registration unexpectedly occupied")
        subprocess.run(["sudo", "-n", "tee", str(REGISTRY / "register")],
                       input=registration, stdout=subprocess.DEVNULL, check=True)
        raw = registry_matches(REGISTRY / NAME, launcher, magic, mask)
        receipt.write_text(raw, encoding="ascii")
        print("B6 exec fixture: verified disposable hosted arm64_exe registration")
        print(raw, end="")
    except BaseException:
        remove_owned(state, receipt)
        raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    install = commands.add_parser("setup")
    install.add_argument("root", type=Path)
    install.add_argument("work", type=Path)
    install.add_argument("state", type=Path)
    install.add_argument("mode", choices=MODES)
    install.add_argument("receipt", type=Path)
    compile_check = commands.add_parser("compile-only")
    compile_check.add_argument("output", type=Path)
    remove = commands.add_parser("cleanup")
    remove.add_argument("state", type=Path)
    remove.add_argument("receipt", type=Path)
    args = parser.parse_args()
    try:
        require_host()
        if args.command == "setup":
            setup(args.root.resolve(), args.work.resolve(), args.state.resolve(), args.mode,
                  args.receipt.resolve())
        elif args.command == "compile-only":
            compile_only(args.output.resolve())
        else:
            remove_owned(args.state.resolve(), args.receipt.resolve())
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f"B6 exec fixture environment not prepared: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
