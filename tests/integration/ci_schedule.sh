#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# `on.schedule` with the real daemon: a scheduled run is queued at its time
# while the runner is busy with another project's job, a time missed while the
# daemon was down is made up for by one run, and a restart repeats nothing.

set -eu

test_root_parent=${CKGIT_TEST_ROOT:-${TMPDIR:-/tmp}}
case "${TMPDIR:-}" in
  "$test_root_parent"/*) ;;
  *) echo "TMPDIR must be beneath $test_root_parent" >&2; exit 1 ;;
esac
test_root=$(mktemp -d "$test_root_parent/ckcs.XXXXXX")
runner_pid=
stop_runner() {
  [ -n "$runner_pid" ] || return 0
  kill -TERM "$runner_pid" 2>/dev/null || true
  wait "$runner_pid" 2>/dev/null || true
  runner_pid=
}
cleanup() { stop_runner; rm -rf "$test_root"; }
trap cleanup EXIT HUP INT TERM
fail() {
  echo "$1" >&2
  [ -f "$test_root/runner.log" ] && sed 's/^/runner: /' "$test_root/runner.log" >&2
  exit 1
}

: "${CKGIT_ADMIN:?CKGIT_ADMIN must point at ckgit-admin}"
: "${CK_CI_RUNNER:?CK_CI_RUNNER must point at ck-ci-runnerd}"

repos="$test_root/repos"
state="$test_root/state"
mkdir -p "$repos" "$state/ci" "$test_root/build" "$test_root/run"
chmod 700 "$state" "$state/ci"

project() {  # NAME, the workflow on standard input
  git -c init.defaultBranch=main init -q "$test_root/$1"
  mkdir -p "$test_root/$1/.ckgit"
  cat > "$test_root/$1/.ckgit/ci.yml"
  git -C "$test_root/$1" add -A
  git -C "$test_root/$1" -c user.email=t@example.invalid -c user.name=Test commit -q -m first
  git clone -q --bare "$test_root/$1" "$repos/$1.git"
  "$CKGIT_ADMIN" ci enable "$1" --config "$test_root/server.ini" >/dev/null || fail "ci enable $1 failed"
}
cat > "$test_root/server.ini" <<INI
schema_version=1
repo_root=$repos
control_socket=$test_root/run/control.sock
state_root=$state
ci_build_root=$test_root/build
ci_cache_root=$test_root/cache
ci_claim_delay_ms=0
ci_allow_degraded=true
INI
# A step sees nothing of this test's directory; its cache is the place both know.
project busy <<'YML'
version: 1
cache: [signals]
jobs:
  - name: hold
    steps:
      - run: while [ ! -e "$CKGIT_CACHE_SIGNALS/release" ]; do sleep 0.2; done
YML
# Yearly times never come by themselves while the test runs; a schedule that was
# due two minutes ago does.
due=$(($(date +%s) / 60 - 2))
utc() { date -u -d "@$1" "$2" 2>/dev/null || date -u -r "$1" "$2"; }
project nightly <<YML
version: 1
on:
  schedule: ['$(utc $((due * 60)) '+%M %H %d %m') *']
jobs:
  - name: build
    steps:
      - run: [true]
YML

runs() { ls "$state/ci/runs/$1" 2>/dev/null | wc -l | tr -d ' '; }
wait_for() {  # SECONDS DESCRIPTION COMMAND...
  left=$(($1 * 5)); what=$2; shift 2
  until "$@"; do
    left=$((left - 1))
    [ "$left" -gt 0 ] || fail "timed out waiting for $what"
    sleep 0.2
  done
}
scheduled() { [ "$(runs nightly)" -ge 1 ]; }
busy_running() { grep -qs '^status=running' "$state"/ci/runs/busy/*/run.ini; }
finished() { grep -qs '^status=success' "$state"/ci/runs/nightly/*/run.ini; }
evaluated() { [ "$(sed -n 's/^evaluated_minute=//p' "$state/ci/schedule.ini" 2>/dev/null || echo 0)" -gt "$1" ]; }
start_runner() {
  "$CK_CI_RUNNER" serve --config "$test_root/server.ini" >> "$test_root/runner.log" 2>&1 &
  runner_pid=$!
}

# The runner is busy; the last evaluation was before the scheduled time.
"$CKGIT_ADMIN" ci trigger busy --config "$test_root/server.ini" >/dev/null || fail "could not queue the busy job"
start_runner
wait_for 30 "the busy job" busy_running
stop_time=$((due - 1))
stop_runner
wait_for 5 "the state file" test -f "$state/ci/schedule.ini"
printf 'schema_version=1\nevaluated_minute=%s\n' "$stop_time" > "$state/ci/schedule.ini"
start_runner
wait_for 30 "the busy job after the restart" busy_running
wait_for 30 "the scheduled run while the runner is busy" scheduled
busy_running || fail "the busy job had ended before the scheduled run was queued"

# Once the runner is free, the run is carried out; a restart repeats nothing.
wait_for 30 "the busy job's cache" test -d "$test_root/cache/busy/signals"
touch "$test_root/cache/busy/signals/release"
wait_for 60 "the scheduled run to finish" finished
stop_runner
start_runner
wait_for 90 "another evaluation" evaluated "$(($(date +%s) / 60 - 1))"
sleep 1
[ "$(runs nightly)" = 1 ] || fail "the scheduled time was run $(runs nightly) times"
stop_runner
echo "ci schedule integration passed"
