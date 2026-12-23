#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# Real requests against the dashboard and the pages server: which host names
# they answer to, which requests may change something, and how downloads behave.

set -eu
. "$(dirname "$0")/stop_process.sh"

test_root_parent=${CKGIT_TEST_ROOT:-${TMPDIR:-/tmp}}
case "${TMPDIR:-}" in
  "$test_root_parent"/*) ;;
  *) echo "TMPDIR must be beneath $test_root_parent" >&2; exit 1 ;;
esac
test_root=$(mktemp -d "$test_root_parent/ckwr.XXXXXX")
server_pid=''
pages_pid=''
cleanup() {
  for pid in "$server_pid" "$pages_pid"; do stop_process "$pid" || true; done
  rm -rf "$test_root"
}
trap cleanup EXIT HUP INT TERM
fail() { echo "web_requests: $1" >&2; exit 1; }

: "${CKGIT_ADMIN:?CKGIT_ADMIN must point at ckgit-admin}"
: "${CKGIT_POST_RECEIVE:?CKGIT_POST_RECEIVE must point at the post-receive hook}"
: "${CKGIT_HOSTINGD:?CKGIT_HOSTINGD must point at ck-git-hostingd}"
: "${CK_PAGES:?CK_PAGES must point at ck-pagesd}"

repos="$test_root/repos"
state="$test_root/state"
mkdir -p "$repos" "$state" "$test_root/pages" "$test_root/tmp"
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
pages_http_port=0
pages_public_url=https://pages.example.org
INI

"$CKGIT_ADMIN" create demo --repo-root "$repos" >/dev/null
git init -q --initial-branch=main "$test_root/work"
work() { git -C "$test_root/work" -c user.name=Test -c user.email=test@example.invalid "$@"; }
mkdir "$test_root/work/.ckgit"
printf 'jobs:\n  - name: build\n    steps:\n      - run: true\n' > "$test_root/work/.ckgit/ci.yml"
work add -A
work commit -q -m first
work push -q "$repos/demo.git" main
commit=$(work rev-parse HEAD)

# A queued run that no runner takes stays active for the whole test.
"$CKGIT_ADMIN" ci enable demo --config "$test_root/server.ini" >/dev/null
printf '%040d %s refs/heads/main\n' 0 "$commit" | \
  env CKGIT_STATE_ROOT="$state" CKGIT_CLIENT_ID=mac-studio CKGIT_PROJECT_NAME=demo \
      CKGIT_REPOSITORY_ROOT="$repos" "$CKGIT_POST_RECEIVE" || fail "the post-receive hook failed"
run_id=$(ls "$state/ci/runs/demo")
[ -n "$run_id" ] || fail "the push queued no run"

# More than any memory limit of the daemon, and nothing a filter could shrink.
mkdir "$test_root/large"
large() { git -C "$test_root/large" -c user.name=Test -c user.email=test@example.invalid "$@"; }
git init -q --initial-branch=main "$test_root/large"
for part in 1 2 3; do dd if=/dev/urandom of="$test_root/large/part$part.bin" bs=1048576 count=24 2>/dev/null; done
printf 'small\n' > "$test_root/large/zz.txt"
dd if=/dev/urandom of="$test_root/large/raw.bin" bs=1048576 count=6 2>/dev/null
large add -A
large commit -q -m large
"$CKGIT_ADMIN" create large --repo-root "$repos" >/dev/null
large push -q "$repos/large.git" main
# Two more: one whose first file is missing in the store, one whose last is.
for broken in first last; do
  "$CKGIT_ADMIN" create "broken-$broken" --repo-root "$repos" >/dev/null
  large push -q "$repos/broken-$broken.git" main
done
drop_object() {
  object=$(large rev-parse "HEAD:$2")
  git -C "$repos/$1.git" cat-file -e "$object" || fail "the fixture object is not there"
  if [ ! -f "$repos/$1.git/objects/$(printf %.2s "$object")/${object#??}" ]; then
    for pack in "$repos/$1.git"/objects/pack/*.pack; do mv "$pack" "$test_root/tmp/moved.pack"; done
    rm -f "$repos/$1.git"/objects/pack/*
    git -C "$repos/$1.git" unpack-objects -q < "$test_root/tmp/moved.pack"
  fi
  rm -f "$repos/$1.git/objects/$(printf %.2s "$object")/${object#??}"
}
drop_object broken-first part1.bin
drop_object broken-last zz.txt

# started LOG PATTERN PID: waits for the port a server prints.
started() {
  attempt=0
  while :; do
    started_port=$(sed -n "s/^$2 \\([0-9][0-9]*\\)\$/\\1/p" "$1" 2>/dev/null || true)
    [ -z "$started_port" ] || return 0
    kill -0 "$3" 2>/dev/null || { cat "$1" >&2; fail "a server exited"; }
    attempt=$((attempt + 1))
    [ "$attempt" -lt 100 ] || fail "a server never became ready"
    sleep .1
  done
}
"$CKGIT_HOSTINGD" --config "$test_root/server.ini" > "$test_root/server.log" 2>&1 &
server_pid=$!
started "$test_root/server.log" 'ck-git-hostingd: loopback HTTP ready on' "$server_pid"
port=$started_port
base="http://127.0.0.1:$port"
"$CK_PAGES" serve --config "$test_root/server.ini" > "$test_root/pages.log" 2>&1 &
pages_pid=$!
started "$test_root/pages.log" 'ck-pagesd: pages ready on' "$pages_pid"
pages_base="http://127.0.0.1:$started_port"

# answer URL [curl options]: the status; the page is in body, the header in headers.
answer() {
  answer_url=$1
  shift
  curl --path-as-is --max-time 10 --silent --show-error -D "$test_root/headers" -o "$test_root/body" \
    -w '%{http_code}' "$@" "$answer_url"
}
expect() {
  expected=$1
  what=$2
  shift 2
  status=$(answer "$@")
  [ "$status" = "$expected" ] || { cat "$test_root/headers" "$test_root/body" >&2; fail "$what: $status instead of $expected"; }
}

# --- Host names -------------------------------------------------------------
attempt=0
until [ "$(answer "$base/project/demo")" = 200 ]; do
  attempt=$((attempt + 1)); [ "$attempt" -lt 100 ] || fail "the project was never indexed"
  sleep .1
done
expect 200 "a tunnel from another local port" "$base/project/demo" -H 'Host: localhost:51234'
expect 200 "the configured public name" "$base/project/demo" -H 'Host: git.example.org'
expect 200 "HTTP/1.0 without a name" "$base/project/demo" --http1.0 -H 'Host:'
for host in "rebind.example:$port" "sub.git.example.org" "127.0.0.1.example" "192.168.1.9"; do
  expect 421 "the foreign name $host" "$base/project/demo" -H "Host: $host"
  grep -q "http_hosts=" "$test_root/body" || fail "the refusal does not name the key"
  ! grep -qi "demo\|<" "$test_root/body" || fail "the refusal shows something of the server"
done
expect 421 "a foreign name again" "$base/project/demo" -H "Host: rebind.example"
[ "$(grep -c 'http_hosts=rebind.example' "$test_root/server.log")" = 1 ] ||
  { cat "$test_root/server.log" >&2; fail "the log does not name a refused host exactly once"; }

for host in rpi4:8421 rpi4.local 192.168.1.9:8421 pages.example.org localhost; do
  expect 404 "pages under $host" "$pages_base/none/" -H "Host: $host"
done
expect 421 "pages under a foreign name" "$pages_base/none/" -H 'Host: rebind.example'
grep -q 'pages_http_hosts=rebind.example' "$test_root/body" || fail "the pages refusal does not name the key"
grep -q 'pages_http_hosts=rebind.example' "$test_root/pages.log" || fail "the pages log does not name the refused host"

# --- Actions ----------------------------------------------------------------
run_page="$base/project/demo/ci/$run_id"
still_queued() { grep -q '^status=pending' "$state/ci/runs/demo/$run_id/run.ini" &&
  [ -z "$(find "$state/ci" -name '*cancel*' -print)" ] || fail "$1 cancelled the run"; }
expect 200 "the run page" "$run_page"
grep -qi '^Referrer-Policy: same-origin' "$test_root/headers" || fail "browsers would withhold the Origin of our own forms"
grep -qi '^Cache-Control: no-store' "$test_root/headers" || fail "a page with a token may be stored"
token=$(sed -n 's/.*name="token" value="\([0-9a-f]*\)".*/\1/p' "$test_root/body")
[ "${#token}" = 32 ] || fail "the run page has no form token"
own="Origin: http://127.0.0.1:$port"
expect 405 "a GET" "$run_page/cancel"
grep -qi '^Allow: POST' "$test_root/headers" || fail "405 does not name the allowed method"
expect 405 "a POST to a page" "$run_page" -d "token=$token"
expect 403 "no token" "$run_page/cancel" -X POST -H "$own" -H 'Sec-Fetch-Site: same-origin'
expect 403 "a wrong token" "$run_page/cancel" -d "token=00000000000000000000000000000000" -H "$own"
expect 403 "a withheld origin from another site" "$run_page/cancel" -d "token=$token" -H 'Origin: null' -H 'Sec-Fetch-Site: cross-site'
expect 403 "a withheld origin alone" "$run_page/cancel" -d "token=$token" -H 'Origin: null'
expect 403 "another origin" "$run_page/cancel" -d "token=$token" -H 'Origin: http://evil.example'
expect 403 "another local port" "$run_page/cancel" -d "token=$token" -H "Origin: http://127.0.0.1:$((port + 1))"
expect 403 "a public name" "$run_page/cancel" -d "token=$token" -H 'Host: git.example.org' -H 'Origin: https://git.example.org'
expect 403 "a proxy" "$run_page/cancel" -d "token=$token" -H "$own" -H 'X-Forwarded-For: 203.0.113.9'
expect 421 "a foreign name" "$run_page/cancel" -d "token=$token" -H 'Host: rebind.example'
expect 400 "an oversized form" "$run_page/cancel" -d "token=$token&pad=$(printf '%05000d' 0)"
still_queued "a refused request"
expect 200 "the run page under a public name" "$run_page" -H 'Host: git.example.org'
! grep -q 'name="token"\|<form method="post"' "$test_root/body" || fail "a public reader is offered an action"
expect 303 "the form of our own page" "$run_page/cancel" -d "token=$token" -H "$own" -H 'Sec-Fetch-Site: same-origin'
grep -qi "^Location: /project/demo/ci/$run_id" "$test_root/headers" || fail "the action does not lead back to the run"
# No runner has it, so it ends at once instead of waiting for one to see a marker.
grep -q '^status=cancelled' "$state/ci/runs/demo/$run_id/run.ini" || fail "the accepted request did not cancel the run"
expect 200 "the project page" "$base/project/demo"
grep -q 'CI cancel requested · <strong>dashboard</strong>' "$test_root/body" || fail "the cancellation left no event"

# --- Downloads --------------------------------------------------------------
for project in large broken-first broken-last; do
  attempt=0
  until [ "$(answer "$base/project/$project")" = 200 ]; do
    attempt=$((attempt + 1)); [ "$attempt" -lt 200 ] || fail "$project was never indexed"
    sleep .1
  done
done
large_id=$(large rev-parse HEAD)
archive="$base/project/large/archive/$large_id.tar"

# An archive is passed on while Git writes it: complete, with little memory.
baseline=$(ps -o rss= -p "$server_pid" | tr -d ' ')
curl --silent --show-error --fail -D "$test_root/headers" -o "$test_root/large.tar" "$archive" &
download=$!
while kill -0 "$download" 2>/dev/null; do
  rss=$(ps -o rss= -p "$server_pid" | tr -d ' ')
  [ "$rss" -le $((baseline + 32768)) ] || { kill "$download"; fail "the daemon grew from $baseline to $rss KiB for an archive"; }
  sleep .05
done
wait "$download" || fail "the archive did not arrive"
grep -qi '^Transfer-Encoding: chunked' "$test_root/headers" || fail "the archive was collected before it was sent"
mkdir "$test_root/unpacked"
tar -xf "$test_root/large.tar" -C "$test_root/unpacked"
diff -r -x .git "$test_root/large" "$test_root/unpacked"/* || fail "the archive differs from the commit"
expect 200 "an archive for an HTTP/1.0 client" "$archive" --http1.0
cmp -s "$test_root/body" "$test_root/large.tar" || fail "the HTTP/1.0 archive differs"
expect 200 "a part of an archive" "$archive" -H 'Range: bytes=0-9'
expect 200 "the header of an archive" "$archive" -I
expect 304 "a known archive" "$archive" -H "If-None-Match: W/\"archive-$large_id-tar\""

# A failing Git is never mistaken for a complete file.
expect 503 "an archive that fails at once" "$base/project/broken-first/archive/heads/main.tar"
grep -qi '^Retry-After: ' "$test_root/headers" || fail "503 does not say when to come back"
for version in 1.0 1.1; do
  if curl "--http$version" --silent -o "$test_root/body" "$base/project/broken-last/archive/heads/main.tar"; then
    fail "an incomplete archive looks complete over HTTP/$version"
  fi
  [ "$(wc -c < "$test_root/body")" -gt 1000000 ] || fail "the archive failed before it was sent"
done

# Three downloads run at a time, whatever they are; pages stay available.
git_archives() { ps -A -o args= | grep -c "[g]it-dir $repos/large.git archive" || true; }
slow=''
for number in 1 2 3; do
  curl --silent --limit-rate 200k -o /dev/null "$archive" &
  slow="$slow $!"
done
attempt=0
until [ "$(git_archives)" = 3 ]; do
  attempt=$((attempt + 1)); [ "$attempt" -lt 100 ] || fail "three archives did not start"
  sleep .1
done
expect 503 "a fourth archive" "$archive"
grep -qi '^Retry-After: ' "$test_root/headers" || fail "a busy server does not say when to come back"
expect 503 "a large raw file beside them" "$base/project/large/raw/$large_id:raw.bin"
expect 200 "a small raw file beside them" "$base/project/large/raw/$large_id:zz.txt"
expect 200 "a page beside them" "$base/project/large"
# Git ends with its reader, and the place is free again.
for pid in $slow; do kill "$pid"; wait "$pid" 2>/dev/null || true; done
attempt=0
until [ "$(git_archives)" = 0 ]; do
  attempt=$((attempt + 1)); [ "$attempt" -lt 100 ] || fail "Git goes on for clients that have left"
  sleep .1
done
expect 200 "an archive after the others have left" "$archive"

# A client continues a file only while it is still the same one.
raw="$base/project/large/raw/$large_id:raw.bin"
expect 200 "a raw file" "$raw"
etag=$(tr -d '\r' < "$test_root/headers" | sed -n 's/^[Ee][Tt]ag: //p')
[ -n "$etag" ] || fail "a raw file has no entity tag"
expect 206 "the rest of a raw file" "$raw" -H 'Range: bytes=100-' -H "If-Range: $etag"
expect 206 "a range without a condition" "$raw" -H 'Range: bytes=100-199'
expect 200 "the rest of another file" "$raw" -H 'Range: bytes=100-' -H 'If-Range: "another"'
expect 200 "a weak condition" "$raw" -H 'Range: bytes=100-' -H "If-Range: W/$etag"
expect 200 "a condition by date" "$raw" -H 'Range: bytes=100-' -H 'If-Range: Wed, 23 Dec 2026 10:00:00 GMT'
cmp -s "$test_root/body" "$test_root/large/raw.bin" || fail "the raw file differs"

# --- All projects -----------------------------------------------------------
expect 200 "the filtered list" "$base/?q=DEM"
grep -q 'href="/project/demo"' "$test_root/body" || fail "the filter lost the project"
expect 200 "a filter without a match" "$base/by-name?q=nothing-like-this&ci=failing"
! grep -q 'href="/project/demo"' "$test_root/body" || fail "the filter does not filter"
expect 200 "a search over all projects" "$base/search?q=NAME%3A%20build"
grep -q '/project/demo/source/heads/main:.ckgit/ci.yml#L2' "$test_root/body" || fail "the search misses a line"
expect 303 "the search form of a project" "$base/project/demo/search?ref=heads/main&q=name&case=exact"
grep -q '^Location: /project/demo/search/heads/main:name?case=exact' "$test_root/headers" || fail "the search form loses its choice"
expect 200 "the page it leads to" "$base/project/demo/search/heads/main:name?case=exact"
expect 302 "a short commit name" "$base/project/demo/commit/$(printf '%.8s' "$commit")"
tr -d '\r' < "$test_root/headers" | grep -qx "Location: /project/demo/commit/$commit" || fail "a short commit name leads elsewhere"
expect 404 "an unknown address" "$base/nothing"
grep -q '<h1>Page not found</h1>' "$test_root/body" || fail "an unknown address has the wrong title"
! grep -qi '^Retry-After' "$test_root/headers" || fail "an unknown address is worth no retry"

# --- Monitoring -------------------------------------------------------------
expect 200 "the health page" "$base/healthz"
[ "$(cat "$test_root/body")" = "$(printf 'status: ok\nindex: ok\ncontrol: ok')" ] || { cat "$test_root/body" >&2; fail "unexpected health"; }
grep -qi '^Cache-Control: no-store' "$test_root/headers" || fail "a health answer may be stored"
expect 405 "a POST to the health page" "$base/healthz" -d x=1
expect 421 "the health page under a foreign name" "$base/healthz" -H 'Host: rebind.example'
mv "$test_root/control.sock" "$test_root/control.away"
attempt=0
until [ "$(answer "$base/healthz")" = 503 ]; do
  attempt=$((attempt + 1)); [ "$attempt" -lt 20 ] || fail "a lost control socket goes unnoticed"
  sleep .5
done
grep -qx 'control: failing' "$test_root/body" && grep -qx 'index: ok' "$test_root/body" || fail "the health page names the wrong part"
expect 200 "pages without the control socket" "$base/project/demo"
mv "$test_root/control.away" "$test_root/control.sock"

echo "web requests OK"
