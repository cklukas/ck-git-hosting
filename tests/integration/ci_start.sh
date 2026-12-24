#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# Starting and repeating CI runs from the dashboard: real requests against a
# local server, and a local runner that acts on them.

set -eu
. "$(dirname "$0")/stop_process.sh"

test_root_parent=${CKGIT_TEST_ROOT:-${TMPDIR:-/tmp}}
case "${TMPDIR:-}" in
  "$test_root_parent"/*) ;;
  *) echo "TMPDIR must be beneath $test_root_parent" >&2; exit 1 ;;
esac
test_root=$(mktemp -d "$test_root_parent/ckst.XXXXXX")
server_pid=''
runner_pid=''
cleanup() {
  for pid in "$runner_pid" "$server_pid"; do stop_process "$pid" || true; done
  rm -rf "$test_root"
}
trap cleanup EXIT HUP INT TERM
fail() { echo "ci_start: $1" >&2; exit 1; }

: "${CKGIT_ADMIN:?CKGIT_ADMIN must point at ckgit-admin}"
: "${CK_CI_RUNNER:?CK_CI_RUNNER must point at ck-ci-runnerd}"
: "${CKGIT_POST_RECEIVE:?CKGIT_POST_RECEIVE must point at the post-receive hook}"
: "${CKGIT_HOSTINGD:?CKGIT_HOSTINGD must point at ck-git-hostingd}"

repos="$test_root/repos"
state="$test_root/state"
mkdir -p "$repos" "$state" "$test_root/build" "$test_root/cache" "$test_root/pages" "$test_root/tmp"
chmod 700 "$state"
TMPDIR="$test_root/tmp"
export TMPDIR
GIT_CONFIG_NOSYSTEM=1
export GIT_CONFIG_NOSYSTEM

cat > "$test_root/server.ini" <<INI
schema_version=1
repo_root=$repos
control_socket=$test_root/control.sock
state_root=$state
http_port=0
http_hosts=git.example.org
pages_root=$test_root/pages
ci_build_root=$test_root/build
ci_cache_root=$test_root/cache
ci_allow_degraded=true
ci_runner_labels=here
ci_claim_delay_ms=1
INI

"$CKGIT_ADMIN" create demo --repo-root "$repos" >/dev/null
"$CKGIT_ADMIN" ci enable demo --config "$test_root/server.ini" >/dev/null
git init -q --initial-branch=main "$test_root/work"
work() { git -C "$test_root/work" -c user.name=Test -c user.email=test@example.invalid "$@"; }
mkdir "$test_root/work/.ckgit"
# "test" fails the first time it runs and never again: a failure that is not the
# commit's fault, the reason to run something again. What it remembers is in a
# cache, the one place that outlives a run inside the sandbox of a step. It also
# checks what "build" made.
cat > "$test_root/work/.ckgit/ci.yml" <<YML
version: 2
pages: { job: site, path: out }
cache: [memory]
jobs:
  - name: site
    runs_on: [here]
    steps:
      - run: mkdir -p out && echo hello > out/index.html
  - name: build
    runs_on: [here]
    steps:
      - run: mkdir -p out && echo made > out/stamp
    artifacts: { name: made, paths: [out] }
  - name: test
    runs_on: [here]
    needs: [build]
    needs_artifacts: [build]
    steps:
      - run: test -s "\$CKGIT_NEED_BUILD/out/stamp" && test -e "\$CKGIT_CACHE_MEMORY/tried" || { touch "\$CKGIT_CACHE_MEMORY/tried"; false; }
  - name: after
    runs_on: [here]
    needs: [test]
    steps:
      - run: echo done
YML
work add -A
work commit -q -m first
work push -q "$repos/demo.git" main main:refs/heads/topic
work tag -a -m 'Notes of the first version' v1
work push -q "$repos/demo.git" v1
work checkout -q --orphan broken
printf 'version: 2\njobs: nonsense\n' > "$test_root/work/.ckgit/ci.yml"
work add -A
work commit -q -m broken
work push -q "$repos/demo.git" broken
work checkout -q main
commit=$(work rev-parse HEAD)

start_server() {
  : > "$test_root/server.log"  # the port of the server before must not be read again
  "$CKGIT_HOSTINGD" --config "$test_root/server.ini" > "$test_root/server.log" 2>&1 &
  server_pid=$!
  attempt=0
  while :; do
    port=$(sed -n 's/^ck-git-hostingd: loopback HTTP ready on \([0-9][0-9]*\)$/\1/p' "$test_root/server.log" 2>/dev/null || true)
    [ -z "$port" ] || break
    kill -0 "$server_pid" 2>/dev/null || { cat "$test_root/server.log" >&2; fail "the server exited"; }
    attempt=$((attempt + 1)); [ "$attempt" -lt 600 ] || fail "the server never became ready"
    sleep .1
  done
  base="http://127.0.0.1:$port"
  own="Origin: $base"
  attempt=0
  until [ "$(answer "$base/project/demo/ci/new")" = 200 ] && grep -q 'value="refs/tags/v1"' "$test_root/body"; do
    attempt=$((attempt + 1)); [ "$attempt" -lt 600 ] || fail "the project was never indexed"
    sleep .1
  done
}
start_runner() {
  "$CK_CI_RUNNER" serve --config "$test_root/server.ini" > "$test_root/runner.log" 2>&1 &
  runner_pid=$!
}
stop_runner() { stop_process "$runner_pid" || fail "the runner did not stop"; runner_pid=''; }

# answer URL [curl options]: the status; the page is in body, the header in headers.
answer() {
  answer_url=$1
  shift
  curl --path-as-is --max-time 20 --silent --show-error -D "$test_root/headers" -o "$test_root/body" \
    -w '%{http_code}' "$@" "$answer_url"
}
expect() {
  expected=$1
  what=$2
  shift 2
  status=$(answer "$@")
  [ "$status" = "$expected" ] || { cat "$test_root/headers" >&2; main_part; fail "$what: $status instead of $expected"; }
}
main_part() { sed 's/.*<main/<main/; /^[^<]/d' "$test_root/body" | tail -5 >&2; }
shows() { grep -q -- "$1" "$test_root/body" || { main_part; fail "$2"; }; }
hides() { ! grep -q -- "$1" "$test_root/body" || { main_part; fail "$2"; }; }
location() { tr -d '\r' < "$test_root/headers" | sed -n 's/^[Ll]ocation: //p'; }

# form ACTION [FIELD=VALUE]: the fields of the form on the last page that posts
# to ACTION and has this field, as a browser would send them.
form() {
  tr -d '\n' < "$test_root/body" | sed 's/<form /\
<form /g' | grep "method=\"post\" action=\"$1\"" | sed 's/<\/form>.*//' | {
    if [ -n "${2:-}" ]; then grep "name=\"${2%%=*}\" value=\"${2#*=}\""; else cat; fi
  } | head -1 | sed 's/<input /\
<input /g' | sed -n 's/.*<input type="hidden" name="\([^"]*\)" value="\([^"]*\)".*/\1=\2/p' | paste -sd '&' -
}
press() {  # URL FORM: presses the button of our own page
  expect 303 "the button of $1" "$base$1" -d "$2" -H "$own" -H 'Sec-Fetch-Site: same-origin'
}
runs() { ls "$state/ci/runs/demo" 2>/dev/null | while read -r id; do
    grep -q '^parent_run_id=.' "$state/ci/runs/demo/$id/run.ini" || echo "$id"; done; }
count_runs() { runs | grep -c . || true; }
# landed: the id of the run the last redirect leads to, following the page that
# waits for the CI service.
landed() {
  target=$(location)
  attempt=0
  while :; do
    case "$target" in
      /project/demo/ci/[0-9]*) echo "$target" | sed 's/.*\/ci\///; s/[?#].*//'; return 0 ;;
      /ci/requests/*) ;;
      *) fail "unexpected redirect to '$target'" ;;
    esac
    attempt=$((attempt + 1)); [ "$attempt" -lt 600 ] || fail "the request was never answered"
    if [ "$(answer "$base$target")" = 303 ]; then target=$(location); else sleep .2; fi
  done
}
finished() {  # RUN STATUS
  attempt=0
  # Its results are published after its status is known, and only then can it be
  # started again.
  while ! grep -q '^status=\(success\|failure\|error\|cancelled\|skipped\|timeout\)' "$state/ci/runs/demo/$1/run.ini" ||
      [ -e "$state/ci/groups/$1.ini" ] || [ -e "$state/ci/groups/$1.unpublished" ]; do
    attempt=$((attempt + 1)); [ "$attempt" -lt 600 ] || { cat "$test_root/runner.log" >&2; fail "run $1 never ended"; }
    sleep .1
  done
  grep -q "^status=$2" "$state/ci/runs/demo/$1/run.ini" ||
    { cat "$state/ci/runs/demo/$1/run.ini" "$test_root/runner.log" >&2; fail "run $1 is not $2"; }
}

start_server
start_url=/project/demo/ci/start
new_url=/project/demo/ci/new

# --- Before the button ------------------------------------------------------
expect 200 "the CI page" "$base/project/demo/ci"
shows "href=\"$new_url\"" "the CI page offers no start"
expect 200 "the list of branches and tags" "$base$new_url"
shows '<option value="refs/heads/main" selected>main (default)</option>' "the default branch is not the first choice"
shows '<option value="refs/tags/v1"' "the tag is not in the list"
expect 200 "what main builds" "$base$new_url?ref=refs%2Fheads%2Fmain"
shows "$(echo "$commit" | cut -c1-12)" "the page does not name the commit"
shows '>after<' "the page does not list the jobs"
shows 'publishes this project' "the page does not say that the site is published"
main_form=$(form "$start_url")
[ -n "$main_form" ] || fail "no button to start main"
token=$(echo "$main_form" | sed 's/.*token=\([0-9a-f]*\).*/\1/')
expect 200 "what the tag builds" "$base$new_url?ref=refs%2Ftags%2Fv1"
shows 'publishes the release <strong>v1</strong>' "the page does not say that a release is published"
expect 200 "what topic builds" "$base$new_url?ref=refs%2Fheads%2Ftopic"
shows 'no job for branch topic' "a branch without a job is not explained"
[ -z "$(form "$start_url")" ] || fail "a branch without a job has a button"
expect 200 "an unreadable workflow" "$base$new_url?ref=refs%2Fheads%2Fbroken"
shows 'cannot be built' "an unreadable workflow is not explained"

# --- What may not start anything --------------------------------------------
expect 200 "a HEAD request" "$base$new_url?ref=refs%2Fheads%2Fmain" --head
expect 405 "a HEAD request to a button" "$base/project/demo/ci/$(printf '%020d' 1)-00000000/rerun" --head
expect 405 "a link to the start" "$base$start_url?ref=refs%2Fheads%2Fmain"
expect 405 "a POST to the page of choices" "$base$new_url" -d "$main_form" -H "$own"
expect 403 "no token" "$base$start_url" -d "$(echo "$main_form" | sed "s/token=[^&]*/token=/")" -H "$own"
expect 403 "another origin" "$base$start_url" -d "$main_form" -H 'Origin: http://evil.example'
expect 403 "another site" "$base$start_url" -d "$main_form" -H 'Origin: null' -H 'Sec-Fetch-Site: cross-site'
expect 421 "a foreign name" "$base$start_url" -d "$main_form" -H 'Host: rebind.example'
expect 403 "a public name" "$base$start_url" -d "$main_form" -H 'Host: git.example.org' -H 'Origin: https://git.example.org'
expect 403 "a proxy" "$base$start_url" -d "$main_form" -H "$own" -H 'X-Forwarded-For: 203.0.113.9'
expect 400 "a form without a key" "$base$start_url" -d "token=$token&ref=refs%2Fheads%2Fmain" -H "$own"
expect 400 "an expression instead of a ref" "$base$start_url" -d "$(echo "$main_form" | sed 's/refs[^&]*main/refs\/heads\/main~1/')" -H "$own"
for page in "$new_url?ref=refs%2Fheads%2Fmain" /project/demo/ci; do
  expect 200 "a page under a public name" "$base$page" -H 'Host: git.example.org'
  hides 'method="post"' "a public reader is offered a button"
done
[ -z "$(ls -A "$state/ci/requests" 2>/dev/null || true)" ] || fail "a refused request was stored"
[ "$(count_runs)" = 0 ] || fail "a refused request started a run"

# --- A request outlives restarts, and is handled once -----------------------
# No CI service runs yet.
press "$start_url" "$main_form"
waiting=$(location)
case "$waiting" in /ci/requests/*) ;; *) fail "the reader is not told to wait: $waiting" ;; esac
expect 200 "the waiting page" "$base$waiting"
shows 'Waiting for the CI service' "the page does not say what it waits for"
[ "$(count_runs)" = 0 ] || fail "the web process queued a run itself"
stop_process "$server_pid"
start_server
expect 200 "the waiting page after a restart" "$base$waiting"
shows 'Waiting for the CI service' "the request was lost"
# For later: once the run is under way, this page has no button.
expect 200 "the page to press the button on again" "$base$new_url?ref=refs%2Fheads%2Fmain"
main_form2=$(form "$start_url")
[ -n "$main_form2" ] || fail "no button while the request waits"
start_runner
attempt=0
until [ "$(answer "$base$waiting")" = 303 ]; do
  attempt=$((attempt + 1)); [ "$attempt" -lt 600 ] || { cat "$test_root/runner.log" >&2; fail "the request was never handled"; }
  sleep .1
done
first=$(landed)
finished "$first" failure
[ "$(count_runs)" = 1 ] || fail "one request started $(count_runs) runs"
expect 200 "the run" "$base/project/demo/ci/$first"
shows 'Started from the dashboard' "the run does not say how it was started"
expect 200 "the project" "$base/project/demo"
shows 'CI run started' "no event was recorded"

# The Back button and a second press: the same form again.
new_token=$(echo "$main_form2" | sed 's/.*token=\([0-9a-f]*\).*/\1/')
press "$start_url" "$(echo "$main_form" | sed "s/token=[^&]*/token=$new_token/")"
[ "$(landed)" = "$first" ] || fail "the same form led to another run"
[ "$(count_runs)" = 1 ] || fail "the same form started another run"

# --- Run failed jobs again --------------------------------------------------
run_url="/project/demo/ci/$first"
expect 405 "a link to a button" "$base$run_url/rerun"
expect 200 "the failed run" "$base$run_url"
shows "ckgit-admin ci rerun demo $first" "the page does not show the command"
failed_form=$(form "$run_url/rerun" scope=failed)
all_form=$(form "$run_url/rerun" scope=all)
[ -n "$failed_form" ] && [ -n "$all_form" ] || fail "the run cannot be repeated"
press "$run_url/rerun" "$failed_form"
second=$(landed)
[ "$second" != "$first" ] || fail "repeating leads to the old run"
press "$run_url/rerun" "$failed_form"
[ "$(landed)" = "$second" ] || fail "pressing twice led to two runs"
finished "$second" success
[ "$(grep -l "^parent_run_id=$second" "$state"/ci/runs/demo/*/run.ini | wc -l | tr -d ' ')" = 3 ] ||
  fail "not exactly the failed jobs and the site were built again"
grep -l "^workflow_job=build" "$state"/ci/runs/demo/*/run.ini | wc -l | grep -q '^ *1$' || fail "the successful job ran again"
attempt=0
until find "$test_root/pages" -name index.html | grep -q .; do
  attempt=$((attempt + 1)); [ "$attempt" -lt 600 ] || { ls -R "$test_root/pages" >&2; cat "$test_root/runner.log" >&2; fail "the repaired run did not publish the site"; }
  sleep .1
done
expect 200 "the new run" "$base/project/demo/ci/$second"
shows "href=\"$run_url\"" "the new run does not link the old one"
expect 200 "the old run" "$base$run_url"
shows "href=\"/project/demo/ci/$second\"" "the old run does not link the new one"

# --- Run again, run one job again -------------------------------------------
press "$run_url/rerun" "$all_form"
third=$(landed)
finished "$third" success
grep -l "^workflow_job=build" "$state"/ci/runs/demo/*/run.ini | wc -l | grep -q '^ *2$' || fail "not all jobs ran again"
expect 200 "the third run" "$base/project/demo/ci/$third"
[ -z "$(form "/project/demo/ci/$third/rerun" scope=failed)" ] || fail "a successful run offers to repeat failed jobs"
job_form=$(form "/project/demo/ci/$third/rerun" job=after)
[ -n "$job_form" ] || fail "a job cannot be repeated"
press "/project/demo/ci/$third/rerun" "$job_form"
fourth=$(landed)
finished "$fourth" success
grep -l "^parent_run_id=$fourth" "$state"/ci/runs/demo/*/run.ini > "$test_root/children" || true
[ "$(wc -l < "$test_root/children" | tr -d ' ')" = 1 ] || { ls "$state/ci/runs/demo" >&2; cat "$test_root/children" "$state/ci/runs/demo/$fourth/run.ini" "$test_root/runner.log" >&2; fail "one job was asked for, but not one ran"; }

# --- A run that is under way ------------------------------------------------
stop_runner
expect 200 "main again" "$base$new_url?ref=refs%2Fheads%2Fmain"
form_a=$(form "$start_url")
expect 200 "main again" "$base$new_url?ref=refs%2Fheads%2Fmain"
form_b=$(form "$start_url")
[ "$form_a" != "$form_b" ] || fail "two pages share a key"
before=$(count_runs)
press "$start_url" "$form_a"
press "$start_url" "$form_b"
answer_b=$(location)
"$CK_CI_RUNNER" serve --config "$test_root/server.ini" --once > "$test_root/runner.log" 2>&1
expect 303 "the second answer" "$base$answer_b"
[ "$(count_runs)" = $((before + 1)) ] || fail "two forms for the same commit started two runs"

# --- Refused later ----------------------------------------------------------
work push -q "$repos/demo.git" main:refs/heads/release
sed 's/^version: 2$/version: 2\non: { branches: ["*"] }/' "$test_root/work/.ckgit/ci.yml" > "$test_root/ci.yml"
cp "$test_root/ci.yml" "$test_root/work/.ckgit/ci.yml"
work commit -qam 'every branch'
work push -q "$repos/demo.git" main:refs/heads/release
expect 200 "release" "$base$new_url?ref=refs%2Fheads%2Frelease"
release_form=$(form "$start_url")
[ -n "$release_form" ] || fail "release has no button"
press "$start_url" "$release_form"
refused=$(location)
git --git-dir "$repos/demo.git" update-ref -d refs/heads/release
"$CK_CI_RUNNER" serve --config "$test_root/server.ini" --once > "$test_root/runner.log" 2>&1
expect 200 "the refusal" "$base$refused"
shows 'Nothing was started' "the refusal is not visible"
shows 'no branch release any more' "the refusal has no reason"

expect 404 "a request nobody made" "$base/ci/requests/$(printf '%020d' 1)-00000000"

# --- An operator may allow actions under the public name --------------------
stop_process "$server_pid"
echo 'http_public_actions=true' >> "$test_root/server.ini"
start_server
expect 200 "main under the public name" "$base$new_url?ref=refs%2Fheads%2Fmain" -H 'Host: git.example.org'
public_form=$(form "$start_url")
[ -n "$public_form" ] || fail "the setting has no effect"
expect 303 "a start under the public name" "$base$start_url" -d "$public_form" -H 'Host: git.example.org' \
  -H 'Origin: https://git.example.org' -H 'Sec-Fetch-Site: same-origin'
expect 403 "another origin with the setting" "$base$start_url" -d "$public_form" -H 'Host: git.example.org' \
  -H 'Origin: https://evil.example'

echo "ci start OK"
