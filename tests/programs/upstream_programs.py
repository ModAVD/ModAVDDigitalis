#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Whole ARM64 programs, on a real ARM64 machine and in the three modes.

Upstream's test programs carry their own expected values. CoreMark checks itself
and prints checksums, which have to be the ones of its documentation and of the
ARM run. The zlib filter works on data that Python makes, and Python's own zlib
reads what it writes and writes what it reads.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import random
import re
import signal
import subprocess
import sys
import xml.etree.ElementTree as ET
import zlib

HERE = Path(__file__).resolve().parent
MODES = ("interpret-only", "lite-translate-or-interpret", "two-gear")
SIDES = ("native", *MODES)
TESTS = HERE.parents[1] / "src/binary_translation/tests"
DEFERRED = HERE.parents[1] / "tests/android/upstream/deferred.tsv"
PASSED = "passed"
# Run one by one, as many of them end the process on purpose or by accident.
SINGLE = "ndk_program_tests"
WHOLE = {"inline_asm_tests": "main_arm64.cc", "inline_asm_tests_precise_fp": "precise_fp_arm64.cc"}
CONTROL = "ProgramsControl.ChangedByte"
CONTROL_RESULT = "failed: Expected equality of these values: got Which is: 86 0x57 Which is: 87"
# On Android only: they need its properties, its list of processors or its runtime.
# elsewhere.tsv names the cases that measure these files. The children of clone_test.cc
# are processes that share the memory. The C library of the Linux runner does not know
# of them, skips the wake-up when one of them unlocks a mutex, and now and then the
# other one sleeps for good.
ANDROID_FILES = ("clone_test.cc", "signal_stress_test.cc", "system_properties_test.cc", "arm64/cpu_features_test.cc")
# In file_test.cc, but about system calls and symbols of 32-bit ARM.
ARM32_CASES = {"File.Getdents", "File.FdPrintf"}
SEEDS = {"coremark": ("0x0", "0x0", "0x66"), "coremark-control": ("0x3415", "0x3415", "0x66")}
ITERATIONS = 300
# https://github.com/eembc/coremark, README.md and core_main.c: 2K performance run.
CHECKSUMS = {"seedcrc": "0xe9f5", "[0]crclist": "0xe714", "[0]crcmatrix": "0x1fd7", "[0]crcstate": "0x8e3a"}
LEVELS = ("1", "6", "9")


def upstream_files():
    """The sources that Android.bp names for ARM64, without the ones above, and two more that compile."""
    bp = re.sub(r"/\*.*?\*/|//[^\n]*", "", (TESTS / "ndk_program_tests/Android.bp").read_text(encoding="utf-8"), flags=re.S)
    common = re.findall(r'filegroup\s*\{\s*name:\s*"berberis_ndk_program_tests_srcs",\s*srcs:\s*\[(.*?)\]', bp, re.S)
    if len(common) != 1:
        raise ValueError("The common sources of the program tests are not where they were")
    files = re.findall(r'"([^"]+\.cc)"', common[0])
    files += ["clone3_test.cc", "file_test.cc", "futex_test.cc"]
    files += sorted(str(p.relative_to(TESTS / "ndk_program_tests").as_posix())
                    for p in (TESTS / "ndk_program_tests/arm64").glob("*.cc"))
    files = [name for name in files if name not in ANDROID_FILES]
    if len(set(files)) != len(files) or any(not (TESTS / "ndk_program_tests" / name).is_file() for name in files):
        raise ValueError("Missing or repeated source of the program tests")
    return files


def cases_in(path):
    text = re.sub(r"/\*.*?\*/|//[^\n]*", "", path.read_text(encoding="utf-8"), flags=re.S)
    names = [f"{group}.{name}" for group, name in re.findall(r"\bTEST(?:_F)?\(\s*(\w+)\s*,\s*(\w+)\s*\)", text)]
    if not names or len(set(names)) != len(names):
        raise ValueError(f"No tests, or one twice: {path.name}")
    return names


def left_out():
    rows = [line.split("\t")[0] for line in DEFERRED.read_text(encoding="utf-8").splitlines()
            if line and not line.startswith("#")]
    return {row.split(":")[-1] for row in rows if row.startswith("upstream-case:ndk:")} | ARM32_CASES


def plan():
    """program -> the cases that have to pass."""
    skip = left_out()
    cases = [case for name in upstream_files() for case in cases_in(TESTS / "ndk_program_tests" / name)]
    result = {SINGLE: [case for case in cases if case not in skip]}
    result.update({program: cases_in(TESTS / "inline_asm_tests" / name) for program, name in WHOLE.items()})
    if any(len(set(names)) != len(names) for names in result.values()):
        raise ValueError("One test name in two sources")
    return result


def items():
    """Item of features.txt -> (program, cases)."""
    skip, planned = left_out(), plan()
    result = {f"upstream/tests/ndk_program_tests/{name}": (
        SINGLE, [case for case in cases_in(TESTS / "ndk_program_tests" / name) if case not in skip])
        for name in upstream_files()}
    for program, name in WHOLE.items():
        result[f"upstream/tests/inline_asm_tests/{name}"] = (program, planned[program])
    source = (TESTS / "inline_asm_tests/main_arm64.cc").read_text(encoding="utf-8")
    literal = [f"{group}.{name}" for group, name, body in
               re.findall(r"^TEST\((\w+), (\w+)\) \{(.*?)^\}", source, re.M | re.S) if "get_fp64_literal()" in body]
    if len(literal) != 1:
        raise ValueError("Not exactly one test calls get_fp64_literal")
    result["upstream/tests/inline_asm_tests/get_fp64_literal.S"] = ("inline_asm_tests", literal)
    return result


def zlib_input():
    """Text that repeats, numbers that hardly do, and zeros. The same everywhere."""
    numbers = random.Random(20261230)
    text = b"".join(b"line %d of %d, seven times %d\n" % (i, i % 97, i * 7) for i in range(4000))
    return text + bytes(numbers.getrandbits(8) for _ in range(60000)) + bytes(70000) + text[::-1]


def zlib_jobs():
    """job -> (argument, input). The last one is the control: one changed byte."""
    plain = zlib_input()
    packed = zlib.compress(plain, 6)
    damaged = bytearray(packed)
    damaged[len(packed) // 2] ^= 0x10
    jobs = {f"compress-{level}": (level, plain) for level in LEVELS}
    return {**jobs, "decompress": ("d", packed), "decompress-control": ("d", bytes(damaged))}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def execute(command, out, name, timeout, stdin=b""):
    """Run one program and keep everything it said."""
    env = dict(os.environ, TMPDIR="/data/local/tmp")
    # A pipe for the output: File.Select wants a descriptor that is not ready for reading.
    with (out / (name + ".err")).open("wb") as stderr:
        with subprocess.Popen(command, cwd=out, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=stderr, env=env,
                              start_new_session=True) as proc:
            def stop():
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
            try:
                said, _ = proc.communicate(stdin, timeout=timeout)
                code = proc.returncode
            except subprocess.TimeoutExpired:
                stop()
                said, _ = proc.communicate()
                code = f"timeout after {timeout}s"
            finally:
                stop()
    (out / (name + ".out")).write_bytes(said)
    return code


def run(args):
    out = args.output.resolve()
    out.mkdir(parents=True)
    prefix = [] if args.mode == "native" else ["bash", str(args.runner.resolve()), args.mode, str(args.root.resolve())]
    build = args.build.resolve()
    receipts = {"mode": args.mode, "programs": {}, "exits": {}}
    for line in (build / "SHA256SUMS").read_text().splitlines():
        value, name = line.split("  ")
        if digest((build / name).read_bytes()) != value:
            raise ValueError(f"{name} is not the program that was built")
        (build / name).chmod(0o755)
        receipts["programs"][name] = value

    def save():
        (out / "receipts.json").write_text(json.dumps(receipts, indent=1, sort_keys=True) + "\n")

    def one(program, case, timeout):
        name = f"{program}.{case}"
        receipts["exits"][name] = execute(
            [*prefix, str(build / program), "--gtest_color=no", "--gtest_also_run_disabled_tests",
             f"--gtest_filter={'*' if case == 'all' else case}", f"--gtest_output=xml:{out / (name + '.xml')}"],
            out, name, timeout)
        save()

    planned = plan()
    for program in WHOLE:
        one(program, "all", 600)
        # Once more in a process of its own, to show whether the cases before it matter.
        # That never changes the result, see whole_results.
        for case, state in whole_results(out, receipts, program, planned[program]).items():
            if case != "all" and state != PASSED:
                one(program, case, 60)
    for case in [*planned[SINGLE], CONTROL]:
        one(SINGLE, case, 60)
    for job, seeds in SEEDS.items():
        receipts["exits"][job] = execute([*prefix, str(build / "coremark"), *seeds, str(ITERATIONS), "7", "1", "2000"],
                                         out, job, 300)
    for job, (argument, data) in zlib_jobs().items():
        if argument == "d":
            (out / (job + ".in")).write_bytes(data)
        receipts["exits"][job] = execute([*prefix, str(build / "zlib_filter"), argument], out, job, 120, data)
    save()
    for name, state in sorted(judge(out).items()):
        if state != PASSED:
            print(f"{args.mode} {name}: {state}", flush=True)
    return 0


def ending(code):
    if type(code) is not int:
        return str(code)
    return f"signal {-code}" if code < 0 else f"exit {code}"


def recorded(out, name):
    """case -> state, for every case in the result file of one process. Empty without a file."""
    try:
        rows = [row for row in ET.parse(out / (name + ".xml")).iter("testcase") if row.get("status") == "run"]
    except (OSError, ET.ParseError):
        return {}
    result = {}
    for row in rows:
        failures = [" ".join(f.get("message", "").split("\n", 1)[-1].split()) for f in row.findall("failure")]
        if failures:
            state = "failed: " + " / ".join(failures)
        elif row.get("result") != "completed" or row.find("skipped") is not None:
            state = f"not completed: {row.get('result')}"
        else:
            state = PASSED
        result[f"{row.get('classname')}.{row.get('name')}"] = state
    return result


def expected_exit(states):
    return 1 if any(state.startswith("failed: ") for state in states) else 0


def result_alone(out, receipts, program, case):
    """The result of a case that had a process of its own."""
    name = f"{program}.{case}"
    if name not in receipts["exits"]:
        return "no result"
    code = receipts["exits"][name]
    state = recorded(out, name).get(case)
    if state is None:
        return ending(code) if code != 0 else "no result"
    if code == expected_exit([state]):
        return state
    return ending(code) if state == PASSED else f"{state}; {ending(code)}"


def whole_results(out, receipts, program, cases):
    """The results of a program that ran all its cases in one process, and as "all" how that process ended.

    Only this one process counts. A case that failed in it and passes alone has failed:
    the cases before it are what makes the difference, such as code that is translated
    already. Without a result file the cases show what they do alone, and "all" is wrong.
    """
    name = f"{program}.all"
    code = receipts["exits"].get(name, "no result")
    states = recorded(out, name)
    if not states:
        result = {case: result_alone(out, receipts, program, case) for case in cases}
        return {**result, "all": ending(code) if code != 0 else "no result"}
    result = {case: states.get(case, "no result") for case in cases}
    problems = []
    if code != expected_exit(states.values()):
        failed = sum(state.startswith("failed: ") for state in states.values())
        problems.append(f"{ending(code)} with {failed} failed tests")
    # Tests with parameters, whose names are not in the source.
    problems += [f"{case} {state}" for case, state in sorted(states.items()) if case not in result and state != PASSED]
    return {**result, "all": "; ".join(problems) or PASSED}


def alone(out, name, state):
    """For the message about a wrong case of a whole program: what it does in a process of its own."""
    program, _, case = name.partition(".")
    receipts = json.loads((out / "receipts.json").read_text())
    if program not in WHOLE or case == "all" or name not in receipts["exits"]:
        return ""
    other = result_alone(out, receipts, program, case)
    return "" if other == state else f" (alone: {other})"


def coremark_state(out, receipts, job, reference=None):
    if receipts["exits"].get(job) != 0:
        return ending(receipts["exits"].get(job, "no result"))
    text = (out / (job + ".out")).read_text(errors="replace")
    fields = dict(re.findall(r"^(\S+)\s*: (\S+)\s*$", text, re.M))
    wrong = [f"{key} is {fields.get(key)}, not {value}" for key, value in CHECKSUMS.items() if fields.get(key) != value]
    if "[0]crcfinal" not in fields or fields.get("Iterations") != str(ITERATIONS):
        wrong.append("no complete run")
    elif reference is not None and fields["[0]crcfinal"] != reference:
        wrong.append(f"[0]crcfinal is {fields['[0]crcfinal']}, not {reference}")
    return "; ".join(wrong) or PASSED


def coremark_final(out):
    found = re.findall(r"^\[0\]crcfinal\s*: (\S+)\s*$", (out / "coremark.out").read_text(errors="replace"), re.M)
    return found[0] if len(found) == 1 else "missing"


def zlib_state(out, receipts, job, argument, data):
    if receipts["exits"].get(job) != 0:
        return ending(receipts["exits"].get(job, "no result"))
    got, plain = (out / (job + ".out")).read_bytes(), zlib_input()
    if argument == "d":  # As packed on the machine that ran the program.
        data = (out / (job + ".in")).read_bytes()
        try:
            if zlib.decompress(data) != plain:
                return "other input"
        except zlib.error:
            return "damaged input was accepted"
    line = (f"crc32={zlib.crc32(plain):08x} adler32={zlib.adler32(plain):08x} "
            f"in={len(data)} out={len(got)}")
    if (out / (job + ".err")).read_text(errors="replace").splitlines()[-1:] != [line]:
        return "other checksums"
    try:
        same = (got if argument == "d" else zlib.decompress(got)) == plain
    except zlib.error as error:
        return f"unreadable: {error}"
    return PASSED if same else "other data"


def judge(out, reference=None):
    """Every result of one side, recomputed from what the programs left behind."""
    receipts = json.loads((out / "receipts.json").read_text())
    states = {}
    for program, cases in plan().items():
        results = (whole_results(out, receipts, program, cases) if program in WHOLE else
                   {case: result_alone(out, receipts, program, case) for case in cases})
        states.update({f"{program}.{case}": state for case, state in results.items()})
    states["coremark"] = coremark_state(out, receipts, "coremark", reference and coremark_final(reference))
    jobs = zlib_jobs()
    for job, (argument, data) in jobs.items():
        if not job.endswith("-control"):
            states["zlib." + job] = zlib_state(out, receipts, job, argument, data)
            if reference and argument != "d" and (out / (job + ".out")).read_bytes() != (reference / (job + ".out")).read_bytes():
                states["zlib." + job] = "other compressed bytes than on ARM"
    # The controls go the same way and have to be refused.
    control = result_alone(out, receipts, SINGLE, CONTROL)
    states["control.test"] = PASSED if control == CONTROL_RESULT else f"not refused as expected: {control}"
    control = coremark_state(out, receipts, "coremark-control")
    states["control.coremark"] = PASSED if "seedcrc is" in control else f"not refused as expected: {control}"
    control = zlib_state(out, receipts, "decompress-control", *jobs["decompress-control"])
    states["control.zlib"] = PASSED if control == "exit 3" else f"not refused as expected: {control}"
    return states


def known_results(here):
    """(side, result name) -> exact state.

    A native row is a test whose own expectation is wrong on physical ARM, or in the
    environment of the runner. The result of ARM is the right one then. A row of a
    mode is a result that differs from ARM: measured and wrong, never a pass.
    """
    known = {}
    for line in (here / "upstream-known.tsv").read_text(encoding="utf-8").splitlines():
        if not line or line.startswith("#"):
            continue
        mode, name, state, reason = line.split("\t")
        if mode not in SIDES or (mode, name) in known or not state.strip() or not reason.strip():
            raise ValueError(f"upstream-known.tsv: invalid or repeated row: {line}")
        known[mode, name] = state
    for (mode, name), state in known.items():
        if state == known.get(("native", name), PASSED) if mode != "native" else state == PASSED:
            raise ValueError(f"upstream-known.tsv: the right result is no error: {mode} {name}")
    return known


def item_results():
    """Item -> the result names that it stands on."""
    planned = plan()
    result = {item: [f"{program}.{case}" for case in (*cases, *(["all"] if program in WHOLE else []))]
              for item, (program, cases) in items().items()}
    result["target/ndk_program_tests_static"] = [f"{SINGLE}.{case}" for case in planned[SINGLE]]
    result["target/inline_asm_tests"] = [f"{program}.{case}" for program in WHOLE for case in (*planned[program], "all")]
    result["real/coremark"] = ["coremark"]
    result["real/zlib"] = [f"zlib.compress-{level}" for level in LEVELS] + ["zlib.decompress"]
    return result


def coverage(reports, here=HERE):
    """item -> state on ARM and in each mode, and every error of the reports."""
    errors, sides = [], {}
    known = known_results(here)
    native = reports / "programs-whole-native"
    programs = None
    for side in SIDES:
        out = reports / f"programs-whole-{side}"
        try:
            sides[side] = judge(out, None if side == "native" else native)
            built = json.loads((out / "receipts.json").read_text())["programs"]
            programs = programs or built
            if built != programs:
                raise ValueError("other programs than on ARM")
        except (OSError, ValueError, KeyError) as error:
            errors.append(f"whole programs, {side}: {error}")
            sides[side] = {}
    seen = set()
    for side, states in sides.items():
        for name, state in states.items():
            if known.get((side, name)) == state:
                seen.add((side, name))
                states[name] = PASSED if side == "native" else "known wrong"
            elif state == (PASSED if side == "native" else known.get(("native", name), PASSED)):
                states[name] = PASSED
            else:
                note = alone(reports / f"programs-whole-{side}", name, state)
                errors.append(f"whole programs, {side} {name}: {state}{note}")
                states[name] = "failed"
    for key in sorted(known.keys() - seen):
        if sides[key[0]]:
            errors.append(f"whole programs: known result changed or passed: {key}")
    found = {}
    for item, names in item_results().items():
        row = []
        for side in SIDES:
            states = {sides[side].get(name, "not run") for name in names}
            row.append("not run" if "not run" in states else "value checked" if states == {PASSED}
                       else "known wrong" if states <= {PASSED, "known wrong"} else "failed")
        found[item] = row
    return found, errors


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("sources", help="the program-test sources to compile, one per line")
    p = commands.add_parser("run")
    p.add_argument("build", type=Path)
    p.add_argument("output", type=Path)
    p.add_argument("--mode", choices=SIDES, required=True)
    p.add_argument("--runner", type=Path)
    p.add_argument("--root", type=Path)
    p = commands.add_parser("check", help="judge the reports of all sides")
    p.add_argument("reports", type=Path)
    args = parser.parse_args()
    if args.command == "sources":
        for name in upstream_files():
            print(TESTS / "ndk_program_tests" / name)
        return 0
    if args.command == "run":
        if args.mode != "native" and not (args.runner and args.root):
            parser.error("a mode needs --runner and --root")
        return run(args)
    found, errors = coverage(args.reports)
    for item, row in sorted(found.items()):
        print(item, *row, sep="\t")
    for error in errors:
        print(error, file=sys.stderr)
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())