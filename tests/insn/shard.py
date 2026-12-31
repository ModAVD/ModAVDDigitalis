# SPDX-License-Identifier: Apache-2.0
"""Run several instruction categories one after another in one CI job.

Every category, and every mode of it, gets a new directory and a fresh copy of its references, as in a job of its own.
A failure does not stop the others: it is written down, the rest still runs, and the job fails at the end.
"""
import argparse
import contextlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import signal
import subprocess
import sys
import time

HERE = Path(__file__).resolve().parent
PYTHON = [sys.executable, "-I", "-B"]
MODES = ("interpret-only", "lite-translate-or-interpret", "two-gear")
GUEST_TMP = Path("/data/local/tmp")
BINFMT = Path("/proc/sys/fs/binfmt_misc")
NATIVE_SHARDS, GUEST_SHARDS = 4, 8
# One command may take this long. The slowest took under 3 minutes; a stuck one must not cost the others their results.
LIMIT = 15 * 60
MEMORY_AUX = ("mem-pair", "mem-lse", "mem-order")
SUPPLEMENT = ("crypto-aes-poly", "sys-state-hints")
# These need the pinned QEMU 11.1.4. The others are compared with the distribution's.
PINNED_QEMU = ("sys-", "mem-", "vector-", "fp-", "branch-")
# Measured seconds (ARM reference; QEMU and the three modes), only to balance the shards. A new category needs no entry.
SECONDS = {
    "add-sub": (52, 173), "branch-address": (11, 9), "branch-auth": (11, 12), "branch-cond": (15, 52),
    "branch-direct": (9, 9), "branch-register": (2, 7), "branch-test": (6, 23), "branch-zero": (60, 311),
    "conditional": (36, 154), "crypto-aes-poly": (27, 14), "crypto-sha-sm": (7, 12), "fp-arithmetic": (10, 109),
    "fp-compare": (12, 61), "fp-convert": (12, 47), "fp-fused": (13, 77), "fp-scalar-simd": (4, 42),
    "logical": (22, 91), "mem-exclusive": (6, 33), "mem-index": (5, 17), "mem-lse": (4, 14), "mem-offset": (12, 32),
    "mem-order": (3, 12), "mem-pair": (11, 37), "mem-structure": (11, 16), "move-crc-reverse": (12, 18),
    "multiply-divide": (29, 85), "shift-bitfield": (35, 110), "sys-isolated": (10, 28), "sys-state-hints": (22, 9),
    "sys-traps": (12, 216), "vector-00": (11, 86), "vector-01": (16, 69), "vector-02": (15, 81), "vector-03": (8, 86),
    "vector-04": (8, 73), "vector-05": (14, 93), "vector-06": (15, 84), "vector-07": (15, 79), "vector-08": (13, 80),
    "vector-09": (13, 74), "vector-10": (8, 95), "vector-11": (14, 76),
}
UNMEASURED = (15, 80)


def plan(categories):
    """The matrices of both jobs. A guest shard takes its references from exactly one native shard."""
    def seconds(names, which):
        return sum(SECONDS.get(name, UNMEASURED)[which] for name in names)

    guest = [[] for _ in range(GUEST_SHARDS)]
    for name in sorted(categories, key=lambda name: (-seconds([name], 1), name)):
        min(guest, key=lambda names: seconds(names, 1)).append(name)
    # Pair the guest shard with the most ARM work with the one that has the least, and so on.
    guest.sort(key=lambda names: seconds(names, 0))
    native = [guest[i] + guest[-1 - i] for i in range(NATIVE_SHARDS)]
    owner = {name: i + 1 for i, names in enumerate(native) for name in names}
    return {
        "native": [{"shard": i + 1, "categories": " ".join(names), "openssl": any(name in SUPPLEMENT for name in names)}
                   for i, names in enumerate(native)],
        "guest": [{"shard": i + 1, "native": owner[names[0]], "categories": " ".join(names),
                   "distribution_qemu": not all(name.startswith(PINNED_QEMU) for name in names),
                   "tables": "\n".join(f"/tests/insn/known-fp/{name}--*.json" for name in names)}
                  for i, names in enumerate(guest) if names],
    }


def execute(command, cwd, env=None, stderr=None):
    """The exit code, or a sentence when the command had to be stopped."""
    command = [str(part) for part in command]
    print("+ " + shlex.join(command), flush=True)
    process = subprocess.Popen(command, cwd=cwd, env=env, stderr=stderr, stdin=subprocess.DEVNULL, start_new_session=True)
    try:
        return process.wait(LIMIT)
    except subprocess.TimeoutExpired:
        return f"stopped after {LIMIT} seconds"
    finally:
        # Also on an interrupt: a probe must not go on beside the next category.
        with contextlib.suppress(ProcessLookupError):
            if os.name == "posix":
                os.killpg(process.pid, signal.SIGKILL)
            else:
                process.kill()
        process.wait()


class Task:
    """One category in one stage, in a directory of its own."""

    def __init__(self, category, stage, folder, env=None):
        self.category, self.stage, self.folder, self.env = category, stage, folder, env
        self.problems = []
        self.seconds = 0.0

    def fail(self, title, reason):
        self.problems.append(f"{title}: {reason}")
        print(f"FAILED {self.category} / {self.stage} / {title}: {reason}", flush=True)

    def step(self, title, command, always=False):
        """Like a workflow step: skipped after a failure unless it always runs."""
        if self.problems and not always:
            return
        with self.group(title):
            code = execute(command, self.folder, self.env)
        if code != 0:
            self.fail(title, code if isinstance(code, str) else f"exit code {code}")

    def rejected(self, title, command, message, always=False):
        """A negative control: the command must fail, and for the reason it was given."""
        if self.problems and not always:
            return
        log = self.folder / "negative.log"
        with self.group(title):
            with log.open("wb") as stderr:
                code = execute(command, self.folder, self.env, stderr)
            text = log.read_text(encoding="utf-8", errors="replace")
            print(text, flush=True)
        if code == 0:
            self.fail(title, "a wrong result was accepted")
        elif isinstance(code, str) or not re.search(message, text):
            self.fail(title, f"failed for another reason ({code})")

    @contextlib.contextmanager
    def group(self, title):
        print(f"::group::{self.category} / {self.stage} / {title}", flush=True)
        try:
            yield
        finally:
            print("::endgroup::", flush=True)


class Shard:
    def __init__(self, work):
        self.work, self.tasks = work, []

    @contextlib.contextmanager
    def task(self, category, stage, env=None):
        folder = self.work / stage / category
        folder.mkdir(parents=True)
        task = Task(category, stage, folder, env)
        self.tasks.append(task)
        started = time.monotonic()
        try:
            yield task
        except Exception as exc:  # A bug or a full disk in one category must not hide the others.
            task.fail("shard.py", f"{type(exc).__name__}: {exc}")
        finally:
            task.seconds = time.monotonic() - started
            shutil.rmtree(folder, ignore_errors=True)

    def finish(self, expected):
        """Report and return the exit code. Anything that was planned and did not run is a failure too."""
        done = [(task.category, task.stage) for task in self.tasks]
        missing = sorted(set(expected) - set(done))
        lines = ["| Category | Stage | Result | Seconds |", "|---|---|---|---:|"]
        for task in self.tasks:
            result = "<br>".join(["**failed**", *task.problems]).replace("|", "\\|") if task.problems else "passed"
            lines.append(f"| {task.category} | {task.stage} | {result} | {task.seconds:.0f} |")
            for problem in task.problems:
                print(f"::error title={task.category} / {task.stage}::{problem}")
        for category, stage in missing:
            lines.append(f"| {category} | {stage} | **did not run** | |")
            print(f"::error title={category} / {stage}::did not run")
        failed = sum(bool(task.problems) for task in self.tasks) + len(missing)
        print(f"{len(done)} of {len(expected)} planned stages ran, {failed} failed or missing", flush=True)
        if summary := os.environ.get("GITHUB_STEP_SUMMARY"):
            with open(summary, "a", encoding="utf-8") as file:
                file.write("\n".join(lines) + "\n")
        return int(bool(failed) or len(done) != len(set(done)) or not expected)


def script(name, *arguments):
    return [*PYTHON, HERE / name, *arguments]


def check(runner, mode, results, *arguments):
    root = ["--root", runner] if mode in MODES else []
    return script("check.py", "--reference", "reference", *root, "--inventory", runner / "inventory", "--mode", mode,
                  "--results", results, *arguments)


def pack(task, archive):
    archive.parent.mkdir(parents=True)
    task.step("pack", ["tar", "-czf", archive, "reference"], always=True)


def native(shard, categories, runner, out, oracle_arguments):
    corpus = runner / "inventory" / "arm64_decoder_encodings.txt"
    for category in categories:
        with shard.task(category, "native") as task:
            task.step("make probes", script("oracle.py", "--category", category, "--output", "reference", "--inventory",
                                            runner / "inventory", "--corpus", corpus, *oracle_arguments))
            task.step("native records", check(runner, "native", "reference/native.json"))
            if category in MEMORY_AUX:
                task.step("memory scenarios", script("memory-aux.py", "reference", "native"), always=True)
            if category == "sys-traps":
                # Calibrate the precise trap comparator against a real native frame.
                task.rejected("changed BRK PC", check(runner, "native", "unused-native.json", "--only", "d4200000",
                                                      "--negative", "wrong-value"),
                              "negative control: wrong trap PC rejected")
            if category in SUPPLEMENT:
                task.step("supplement", script("supplement.py", "--mode", "native", "--category", category, "--reference",
                                               "reference", "--output", "reference/native-supplement.json"), always=True)
            pack(task, out / f"insn-native-{category}" / "reference.tar.gz")
    return [(category, "native") for category in categories]


def qemu_environment(category, pinned):
    """The search path with the right QEMU for this category first; a mix-up would silently change the reference."""
    env = dict(os.environ)
    wanted = category.startswith(PINNED_QEMU)
    if wanted:
        env["PATH"] = str(pinned) + os.pathsep + env.get("PATH", "")
    found = shutil.which("qemu-aarch64", path=env.get("PATH", ""))
    if found is None or (Path(found).resolve().parent == pinned.resolve()) != wanted:
        raise RuntimeError(f"wrong qemu-aarch64 for {category}: {found}")
    return env


def cross_check(shard, category, runner, references, answers, pinned):
    with shard.task(category, "qemu") as task:
        task.step("unpack", ["tar", "-xzf", references / f"insn-native-{category}" / "reference.tar.gz"])
        try:
            task.env = qemu_environment(category, pinned)
            task.step("QEMU records", check(runner, "qemu", "reference/qemu.json"))
            if category in MEMORY_AUX:
                task.step("memory scenarios", script("memory-aux.py", "reference", "qemu"), always=True)
            if category in SUPPLEMENT:
                task.step("supplement", script("supplement.py", "--mode", "qemu", "--category", category, "--reference",
                                               "reference", "--output", "reference/qemu-supplement.json"), always=True)
        finally:
            pack(task, answers / f"insn-answers-{category}" / "answers.tar.gz")


def value_control(task, category, runner):
    """Demonstrate that wrong values are rejected."""
    if category == "sys-traps":
        # This category has exception observations, not numerical passes. Deliberately corrupt only PC in the same
        # fixed BRK as the native control. Its recorded signal-code difference must NOT hide this.
        key = "d4200000"
    elif category == "sys-isolated":
        # Most words here have a listed error. This one never branches.
        key = "f51238bf"
    else:
        rows = json.loads((task.folder / "interpret-only.json").read_text(encoding="utf-8"))["rows"]
        key = next((key for key in sorted(rows) if rows[key]["status"] == "passed"), None)
        if key is None:
            task.fail("wrong value", "no instruction passed, so there is no value to change")
            return
    task.rejected("wrong value", check(runner, "interpret-only", "unused.json", "--only", key, "--negative", "wrong-value"),
                  r"negative control: wrong (X[0-9]+|V[0-9]+|NZCV|trap PC) rejected", always=True)


def compare(shard, category, mode, runner, answers, results):
    with shard.task(category, mode) as task:
        try:
            task.step("unpack", ["tar", "-xzf", answers / f"insn-answers-{category}" / "answers.tar.gz"])
            task.step("compare", check(runner, mode, f"{mode}.json"))
            if category in MEMORY_AUX:
                task.step("memory scenarios", script("memory-aux.py", "reference", mode, "--root", runner), always=True)
            if category in SUPPLEMENT:
                task.step("supplement", script("supplement.py", "--mode", mode, "--category", category, "--reference",
                                               "reference", "--root", runner, "--output", f"{mode}-supplement.json"),
                          always=True)
            if mode == "interpret-only":
                value_control(task, category, runner)
            if category == "add-sub" and mode == "two-gear":
                task.rejected("missing heavy evidence", check(runner, mode, "unused.json", "--only", "0b000000",
                                                              "--negative", "no-heavy"),
                              "negative control: absent heavy rejected")
            if category == "add-sub" and mode == "interpret-only":
                task.step("missing backlog entry", script("negative-inventory.py",
                                                          runner / "inventory" / "arm64_decoder_encodings.txt"))
        finally:
            target = results / f"insn-results-{category}-{mode}"
            target.mkdir(parents=True)
            for name in (f"{mode}.json", f"{mode}.progress.jsonl", f"aux-{mode}.json", f"{mode}-supplement.json",
                         f"{category}--{mode}.json"):
                if (task.folder / name).is_file():
                    shutil.copy2(task.folder / name, target / name)
            if not any(target.iterdir()):
                task.fail("results", "no result file")


def make_guest_tmp():
    subprocess.run(["sudo", "install", "-d", "-o", str(os.getuid()), "-g", str(os.getgid()), "-m", "0700",
                    str(GUEST_TMP)], check=True)


def guest(shard, categories, runner, references, pinned, out):
    answers, results = out / "answers", out / "results"
    for category in categories:
        cross_check(shard, category, runner, references, answers, pinned)
    # The QEMU package must not have made the kernel run ARM64 programs through QEMU: a guest that starts one would
    # then be compared with the reference itself.
    if any(BINFMT.glob("qemu-aarch64*")):
        raise SystemExit("qemu-aarch64 is registered with binfmt_misc")
    for mode in MODES:
        # interpret-only has to work without this directory, so all of it runs before the directory exists.
        if mode == MODES[1]:
            make_guest_tmp()
        for category in categories:
            compare(shard, category, mode, runner, answers, results)
    return [(category, stage) for category in categories for stage in ("qemu", *MODES)]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("plan", help="print both matrices for GITHUB_OUTPUT")
    for name in ("native", "guest"):
        command = commands.add_parser(name)
        command.add_argument("--categories", required=True, help="separated by spaces")
        command.add_argument("--runner", type=Path, required=True, help="unpacked arm64-host-runner")
        command.add_argument("--work", type=Path, required=True, help="must not exist yet")
        command.add_argument("--out", type=Path, required=True)
        if name == "guest":
            command.add_argument("--references", type=Path, required=True, help="output of the native shard")
            command.add_argument("--pinned-qemu", type=Path, required=True, help="directory with QEMU 11.1.4")
        else:
            command.add_argument("oracle", nargs="*", help="after --: more arguments for oracle.py")
    args = parser.parse_args()
    if args.command == "plan":
        sys.path.insert(0, str(HERE))
        import descriptors
        for name, matrix in plan(descriptors.CATEGORIES).items():
            print(f"{name}={json.dumps(matrix, separators=(',', ':'))}")
        return 0
    categories = args.categories.split()
    runner, out, work = args.runner.resolve(), args.out.resolve(), args.work.resolve()
    work.mkdir(parents=True)
    shard = Shard(work)
    if args.command == "native":
        expected = native(shard, categories, runner, out, args.oracle)
    else:
        expected = guest(shard, categories, runner, args.references.resolve(), args.pinned_qemu.resolve(), out)
    return shard.finish(expected)


if __name__ == "__main__":
    sys.exit(main())
