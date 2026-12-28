#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# MODE RUNNER_ROOT STATIC_ARM64_ELF [ARG...]
set -euo pipefail
mode=${1:?missing mode}; root=$(realpath "${2:?missing runner root}"); shift 2
case "$mode" in
  interpret-only|lite-translate-or-interpret|two-gear) ;;
  *) echo "unknown BERBERIS_MODE: $mode" >&2; exit 2 ;;
esac
export BERBERIS_MODE="$mode"
export LD_LIBRARY_PATH="$root/lib64${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
exec "$root/bin/berberis_program_runner_arm64" "$@"
