"""Compare the ARM64 to x86-64 system call table with Linux's own numbers.

This finds a wrong number, a wrong name or swapped arguments. It does not check how
many arguments a call passes on, does not run a call, and says nothing about flags or
structures that differ between the two.
"""
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parent.parent
HEADER = ROOT / "src/binary_translation/kernel_api/arm64/gen_syscall_emulation_arm64_to_x86_64-inl.h"
NUMBERS = ROOT / "scripts/linux-v6.12-syscalls.tsv"
CASE = re.compile(r"^    case (\d+):  // __NR_(\w+)\n((?:      [^\n]*\n)+)", re.M)
DIRECT = re.compile(r"\breturn syscall\((\d+)((?:, \w+)*)\);")
CUSTOM = re.compile(r"\breturn (?:RunGuestSyscall___NR_(\w+)\(|-\d+;)")


def linux_numbers(text):
    rows = {}
    for line in text.splitlines():
        if line and not line.startswith("#"):
            name, arm64, x86_64 = line.split("\t")
            if name in rows:
                raise ValueError(f"duplicate name {name}")
            rows[name] = tuple(None if number == "-" else int(number) for number in (arm64, x86_64))
    return rows


def check(header, numbers):
    """Everything that disagrees, and how many calls go straight to the host."""
    cases, errors, direct = CASE.findall(header), [], 0
    if len(cases) != len(re.findall(r"^\s*case\b", header, re.M)):
        errors.append("a case is not in the expected form")
    if len({number for number, _, _ in cases}) != len(cases):
        errors.append("an ARM64 number is listed twice")
    for number, name, body in cases:
        arm64, x86_64 = numbers.get(name, (None, None))
        if arm64 != int(number):
            errors.append(f"{name}: ARM64 number {number}, Linux has {arm64}")
        forward, custom = DIRECT.findall(body), CUSTOM.findall(body)
        if len(forward) + len(custom) != 1 or len(re.findall(r"\breturn\b", body)) != 1:
            errors.append(f"{name}: not one plain forward or one handler")
        elif forward:
            direct += 1
            (host, arguments), = forward
            count = arguments.count(",")
            if x86_64 != int(host):
                errors.append(f"{name}: x86-64 number {host}, Linux has {x86_64}")
            if arguments != "".join(f", arg_{i + 1}" for i in range(count)) or count > 6:
                errors.append(f"{name}: arguments out of order: {arguments}")
        elif custom[0] and custom[0] != name:
            errors.append(f"{name}: goes to the handler of {custom[0]}")
    return errors, direct


class SyscallNumbersTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.header = HEADER.read_text(encoding="utf-8")
        cls.numbers = linux_numbers(NUMBERS.read_text(encoding="utf-8"))

    def test_translation_table_matches_linux(self):
        errors, direct = check(self.header, self.numbers)
        self.assertEqual(errors, [])
        print(f"{direct} system calls go straight to the host with the right number")
        self.assertGreater(direct, 200)

    def test_known_numbers(self):
        # Written out here so that a damaged table file is noticed.
        for name, wanted in (("read", (63, 0)), ("openat", (56, 257)), ("exit_group", (94, 231)),
                             ("open", (None, 2)), ("clone3", (435, 435)), ("renameat", (38, 264))):
            self.assertEqual(self.numbers[name], wanted)

    def test_wrong_entries_are_reported(self):
        bind = "    case 200:  // __NR_bind\n      return syscall(49, arg_1, arg_2, arg_3);\n"
        self.assertEqual(self.header.count(bind), 1)
        for before, after, message in (
                ("syscall(49,", "syscall(50,", "bind: x86-64 number 50, Linux has 49"),
                ("case 200:", "case 201:", "bind: ARM64 number 201, Linux has 200"),
                ("arg_1, arg_2", "arg_2, arg_1", "bind: arguments out of order"),
                ("__NR_bind", "__NR_listen", "listen: ARM64 number 200, Linux has 201"),
                ("__NR_bind", "__NR_bound", "bound: ARM64 number 200, Linux has None"),
                ("return syscall(49, arg_1, arg_2, arg_3)", "return RunGuestSyscall___NR_listen(arg_1)",
                 "bind: goes to the handler of listen"),
                ("return syscall(49, arg_1, arg_2, arg_3)", "syscall(49, arg_1, arg_2, arg_3)", "bind: not one plain"),
                ("    case 200:  //", "    case 200: //", "not in the expected form")):
            with self.subTest(after=after):
                errors, _ = check(self.header.replace(bind, bind.replace(before, after)), self.numbers)
                self.assertTrue(any(error.startswith(message) or message in error for error in errors), errors)


if __name__ == "__main__":
    unittest.main()
