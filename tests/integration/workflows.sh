#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# The CI definitions, as far as they can be checked without running them.  On
# GitHub: every action is fixed by its commit, every job has a time limit, no
# workflow has more than read access as a whole, nothing from outside is
# written into a command, and the commands are valid shell.  This project's own
# CI file must be one its parser accepts.

set -eu
test_root_parent=${CKGIT_TEST_ROOT:-${TMPDIR:-/tmp}}
test_root=$(mktemp -d "$test_root_parent/ckwf.XXXXXX")
trap 'rm -rf "$test_root"' EXIT
trap 'exit 1' HUP INT TERM
fail() {
  echo "$1" >&2
  exit 1
}
here=$(cd "$(dirname "$0")" && pwd)
cd "$here/../.."
mkdir "$test_root/scripts"

wrong=0
for workflow in .github/workflows/*.yml; do
  awk -v SCRIPTS="$test_root/scripts" -f "$here/workflows.awk" "$workflow" >&2 || wrong=1
done
if command -v bash >/dev/null; then checker=bash; else checker=sh; fi
count=0
for script in "$test_root/scripts"/*; do
  count=$((count + 1))
  "$checker" -n "$script" 2>"$test_root/error" || { echo "${script##*/}: $(cat "$test_root/error")" >&2; wrong=1; }
  # Scripts of this repository that the commands name.
  for name in $(grep -oE '(sh|cmake -P) [.A-Za-z][A-Za-z0-9_./-]*\.(sh|cmake)' "$script" | sed 's/.* //'); do
    [ -f "$name" ] || { echo "${script##*/}: there is no $name" >&2; wrong=1; }
  done
done
[ "$count" -ge 20 ] || fail "only $count commands were found in the workflows"
for script in .github/scripts/*.sh; do
  sh -n "$script" || wrong=1
done
# A real parser too, where one is installed.
if python3 -c 'import yaml' 2>/dev/null; then
  python3 - .github/workflows/*.yml <<'PY' || wrong=1
import sys, yaml
for name in sys.argv[1:]:
    with open(name) as stream:
        document = yaml.safe_load(stream)
    jobs = document["jobs"]
    for job, body in jobs.items():
        needs = body.get("needs", [])
        for other in [needs] if isinstance(needs, str) else needs:
            if other not in jobs:
                sys.exit(f"{name}: {job} needs {other}, which does not exist")
        if ("uses" in body) == ("runs-on" in body):
            sys.exit(f"{name}: {job} needs exactly one of uses and runs-on")
PY
fi
HOME="$test_root" "$CKGIT" ci lint .ckgit/ci.yml >"$test_root/lint" 2>&1 || { cat "$test_root/lint" >&2; wrong=1; }
[ "$wrong" -eq 0 ] || fail "the workflows need a correction"

echo "workflows integration test passed ($count commands)"
