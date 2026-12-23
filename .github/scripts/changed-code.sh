#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# Says whether a push or pull request changes more than documentation, as
# code=true or code=false.  Whatever cannot be decided counts as code: a new
# branch without a known starting point, a rewritten history, a failing git.
#
#   changed-code.sh BASE HEAD

set -eu
base=$1
head=$2

everything() {
  echo "$1: running everything" >&2
  echo code=true
  exit 0
}

case "$base" in
  ''|*[!0]*) ;;
  *) base='' ;;  # GitHub sends zeros for a new branch
esac
[ -n "$base" ] || everything "no base commit"
git merge-base --is-ancestor "$base" "$head" 2>/dev/null || everything "$base is not part of the history"
files=$(git diff --name-only --no-renames "$base" "$head") || everything "git diff failed"
[ -n "$files" ] || everything "no changed files"

# Only what no program and no package is made from.
printf '%s\n' "$files" | while IFS= read -r file; do
  case "$file" in
    docs/*|ckdocs.yml|README.md|CHANGES.md|FINDINGS.md|CONTRIBUTING.md) ;;
    *) printf '%s\n' "$file" ;;
  esac
done >"${TMPDIR:-/tmp}/changed-code.$$"
code=$(head -n 1 "${TMPDIR:-/tmp}/changed-code.$$")
rm -f "${TMPDIR:-/tmp}/changed-code.$$"
if [ -n "$code" ]; then
  echo "changed: $code" >&2
  echo code=true
else
  echo "only documentation was changed" >&2
  echo code=false
fi
