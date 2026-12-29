#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Compile/link the exact same ARM64 native probe in the early and full jobs.
set -euo pipefail
if [[ $# != 1 ]]; then
  echo "Usage: $0 OUTPUT" >&2
  exit 2
fi
here="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
gcc -O2 -Wall -Wextra -Werror -ffreestanding -fno-builtin -fno-stack-protector \
  -fno-pie -no-pie -static -nostdlib -Wl,-e,_start \
  "$here/syscalls.c" "$here/start.S" -o "$1"
# A second small program, whose writable segment has no bytes in the file.
gcc -O2 -Wall -Wextra -Werror -ffreestanding -fno-builtin -fno-stack-protector \
  -fno-pie -no-pie -static -nostdlib -Wl,-e,_start \
  "$here/s2_zero_filesz.c" -o "$1.zero-filesz"
python3 -I -B "$here/s2_fixture.py" zero-filesz "$1.zero-filesz"

