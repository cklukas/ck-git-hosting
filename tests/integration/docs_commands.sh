#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# Every command line of this project's own programs in README.md and docs/ must
# be one the programs understand.  Each is run with an option added at its end
# that does not exist: a program that names this option in its refusal has
# accepted everything before it, and has done nothing else yet.  A program that
# only shows its usage is asked whether that mentions every option.

set -eu
# In some languages [a-z] stands for capitals too.
LC_ALL=C
export LC_ALL
test_root_parent=${CKGIT_TEST_ROOT:-${TMPDIR:-/tmp}}
test_root=$(mktemp -d "$test_root_parent/ckdc.XXXXXX")
trap 'rm -rf "$test_root"' EXIT
trap 'exit 1' HUP INT TERM

here=$(cd "$(dirname "$0")" && pwd)
source_root=$(cd "$here/../.." && pwd)
probe=--ck-no-such-option

# Nothing here may reach a real configuration, server, or browser.
mkdir "$test_root/home" "$test_root/path" "$test_root/cwd"
for tool in ssh scp open xdg-open; do
  printf '#!/bin/sh\nexit 255\n' >"$test_root/path/$tool"
  chmod 0755 "$test_root/path/$tool"
done
PATH="$test_root/path:$PATH"
HOME="$test_root/home"
export PATH HOME
unset XDG_CONFIG_HOME CKGIT_CONFIG 2>/dev/null || true

program_file() {
  case "$1" in
    ckgit) echo "$CKGIT" ;;
    ckgit-admin) echo "$CKGIT_ADMIN" ;;
    ck-git-hostingd) echo "$CKGIT_HOSTINGD" ;;
    ck-git-shell) echo "$CK_GIT_SHELL" ;;
    ck-ci-runnerd|ck-git-runner) echo "$CK_CI_RUNNER" ;;
    ck-pagesd) echo "$CK_PAGES" ;;
    ck-outboxd) echo "$CK_OUTBOX" ;;
    ckdocs) echo "$CKDOCS" ;;
  esac
}

checked=0
elsewhere=0
wrong=0
complain() {  # complain WHERE COMMAND REASON
  wrong=$((wrong + 1))
  printf '%s: %s\n    %s\n' "${1#"$source_root"/}" "$2" "$3" >&2
}

command_help() {  # command_help ARGUMENT...: ckgit's own page for the command these begin with
  words=''
  for word; do
    case "$word" in [a-z]*) words="$words $word" ;; *) break ;; esac
  done
  # shellcheck disable=SC2086  # a list of command names
  "$CKGIT" help $words </dev/null || true
}

# What only the programs for macOS (and Windows) have, under the names they have
# there; ck-git-runner is the runner's name in the Linux package.
only_on_macos() {  # only_on_macos PROGRAM [ARGUMENT...]
  case "$1 ${2:-} ${3:-}" in
    'ck-ci-runnerd check '*|'ckgit-admin runner macos-'*) return 0 ;;
  esac
  return 1
}

check() {  # check WHERE PROGRAM [ARGUMENT...]
  where=$1
  program=$2
  shift 2
  if [ "$(uname -s)" != Darwin ] && only_on_macos "$program" "$@"; then
    elsewhere=$((elsewhere + 1))
    return 0
  fi
  shown="$program $*"
  executable=$(program_file "$program")
  for argument; do
    case "$argument" in
      --help|-h|--version|help)
        # Answered at once, whatever follows.
        "$executable" "$@" >"$test_root/out" 2>&1 </dev/null || complain "$where" "$shown" "$(head -n 1 "$test_root/out")"
        checked=$((checked + 1))
        return 0
        ;;
    esac
  done
  status=0
  (cd "$test_root/cwd" && "$executable" "$@" "$probe") >"$test_root/out" 2>&1 </dev/null || status=$?
  checked=$((checked + 1))
  [ "$status" -eq 2 ] && grep -q -- "$probe" "$test_root/out" && return 0
  if grep -Eq "(unknown|invalid|unexpected)[^:]*(option|argument|command)[: ]+'?-*[A-Za-z]" "$test_root/out"; then
    complain "$where" "$shown" "$(head -n 1 "$test_root/out")"
    return 0
  fi
  # An experimental command a default build answers without looking further.
  if grep -q 'disabled in default builds' "$test_root/out"; then return 0; fi
  { "$executable" --help || true; cat "$test_root/out"; } >"$test_root/usage" 2>&1
  if [ "$program" = ckgit ]; then command_help "$@" >>"$test_root/usage" 2>&1; fi
  for argument; do
    case "$argument" in
      --*)
        option=${argument%%=*}
        grep -qE -- "$option([^a-z-]|\$)" "$test_root/usage" || complain "$where" "$shown" "its usage does not mention $option"
        ;;
    esac
  done
}

find "$source_root/docs" -name '*.md' | LC_ALL=C sort >"$test_root/files"
set -- "$source_root/README.md"
while IFS= read -r file; do set -- "$@" "$file"; done <"$test_root/files"
awk -f "$here/docs_commands.awk" "$@" >"$test_root/commands"

set --
while IFS= read -r word; do
  case "$word" in
    '#@ '*) set -- "${word#'#@ '}" ;;
    '#.') check "$@" ;;
    *) set -- "$@" "$word" ;;
  esac
done <"$test_root/commands"

# The extraction itself must not silently stop finding anything.
[ "$checked" -ge 150 ] || { echo "only $checked commands were found in the documentation" >&2; exit 1; }
[ "$wrong" -eq 0 ] || { echo "$wrong of $checked documented commands are not understood" >&2; exit 1; }
echo "docs commands integration test passed ($checked commands, $elsewhere more for macOS)"
