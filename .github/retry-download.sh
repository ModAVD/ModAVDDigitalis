#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Run a command that only downloads or installs packages, at most three times.
# Builds, tests and checks must not go through this: a failure of theirs counts.
set -euo pipefail
for pause in 10 20 ''; do
  status=0
  "$@" || status=$?
  if [[ "$status" == 0 ]]; then exit 0; fi
  if [[ -n "$pause" ]]; then
    echo "Download failed (exit $status), next attempt in $pause seconds: $*" >&2
    sleep "$pause"
  fi
done
echo "Download failed three times (exit $status): $*" >&2
exit "$status"
