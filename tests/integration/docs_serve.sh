#!/bin/sh
# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# `ckdocs serve` under less friendly conditions than docs_site.sh gives it:
# the output below the documentation it watches, files that Git ignores or
# does not know, clients that connect and say nothing, requests for another
# host name, a missing page, and Ctrl+C in the middle of a build.

set -eu
. "$(dirname "$0")/stop_process.sh"

: "${CKDOCS:?CKDOCS must name the built ckdocs binary}"
[ -x "$CKDOCS" ] || { echo "CKDOCS=$CKDOCS is not executable" >&2; exit 1; }
command -v python3 >/dev/null 2>&1 || { echo "python3 is required for this test" >&2; exit 1; }

test_root_parent=${CKGIT_TEST_ROOT:-${TMPDIR:-/tmp}}
[ -d "$test_root_parent" ] || { echo "Approved temporary volume is unavailable" >&2; exit 1; }
case "${TMPDIR:-}" in
  "$test_root_parent"/*) ;;
  *) echo "TMPDIR must be beneath $test_root_parent" >&2; exit 1 ;;
esac
test_root=$(mktemp -d "$test_root_parent/ckdocs-serve.XXXXXX")
serve_pid=''
idle_pid=''
cleanup() {
  status=$?
  stop_process "$idle_pid" || true
  stop_process "$serve_pid" || true
  rm -rf "$test_root"
  exit "$status"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

fail() {
  echo "docs_serve: $1" >&2
  [ ! -f "$test_root/serve.log" ] || cat "$test_root/serve.log" >&2
  exit 1
}
await() {  # await WHAT COMMAND...: until the command succeeds, at most 15 s
  what=$1
  shift
  attempt=0
  until "$@" >/dev/null 2>&1; do
    attempt=$((attempt + 1))
    [ "$attempt" -lt 600 ] || fail "$what"
    sleep .1
  done
}
start() {  # start ARGUMENTS...: serves until it announces its port, sets port
  : >"$test_root/serve.log"
  "$CKDOCS" serve --port 0 "$@" >"$test_root/serve.log" 2>&1 &
  serve_pid=$!
  await "serve never became ready" grep -q '^ckdocs: serve ready on [0-9]*$' "$test_root/serve.log"
  port=$(sed -n 's/^ckdocs: serve ready on \([0-9]*\)$/\1/p' "$test_root/serve.log")
}
stop() {
  stop_process "$serve_pid" || fail "serve had to be killed"
  serve_pid=''
}
status_of() {  # status_of PATH [CURL OPTIONS...]
  path=$1
  shift
  curl --max-time 60 --silent -o "$test_root/body" -w '%{http_code}' "$@" "http://127.0.0.1:$port$path"
}
served() { curl --max-time 60 --silent "http://127.0.0.1:$port$1" | grep -q "$2"; }
rebuilds() { grep -c '^Rebuilt ' "$test_root/serve.log" || true; }

# ---- a repository whose output lies in the tree it is built from ------------

site="$test_root/work"
mkdir -p "$site/docs/img"
printf 'version: 1\nsite:\n  title: Fixture\n' >"$site/ckdocs.yml"
printf '# Home\n\nWords. ![Later](img/later.png)\n' >"$site/docs/README.md"
git -C "$site" init -q
git -C "$site" config user.name Fixture
git -C "$site" config user.email fixture@example.test
git -C "$site" add -A
git -C "$site" commit -q -m first

start --root "$site" --out "$site/docs/public"
sleep 2
[ "$(rebuilds)" = 0 ] || fail "a build set off the next one"
printf '# Home\n\nEdited. ![Later](img/later.png)\n' >"$site/docs/README.md"
await "an edit was not served" served / Edited
sleep 2
[ "$(rebuilds)" = 1 ] || fail "one edit caused $(rebuilds) rebuilds"

# An image Git does not know yet is reported, and published once it is added:
# `git add` changes nothing but the index.
printf 'png' >"$site/docs/img/later.png"
await "the untracked image was not reported" grep -q "docs/README.md:3: image target 'img/later.png' is not tracked by Git" "$test_root/serve.log"
[ "$(status_of /img/later.png)" = 404 ] || fail "an untracked image was published"
git -C "$site" add docs/img/later.png
await "the image was not published after git add" served /img/later.png png

# ---- requests ---------------------------------------------------------------

# Connections that send nothing, or a request that never ends, keep nobody
# else waiting.
python3 - "$port" "$test_root/idle" <<'PYTHON' &
import socket, sys, time
held = []
for number in range(40):
    connection = socket.create_connection(("127.0.0.1", int(sys.argv[1])))
    if number % 2:
        connection.sendall(b"GET / HTTP/1.1\r\nHost: localh")
    held.append(connection)
open(sys.argv[2], "w").write("held")
time.sleep(60)
PYTHON
idle_pid=$!
await "the idle connections were not made" test -s "$test_root/idle"
for _ in 1 2 3; do
  [ "$(status_of / --max-time 2)" = 200 ] || fail "idle connections blocked a request"
done
stop_process "$idle_pid" || true
idle_pid=''

for host in localhost "127.0.0.1:$port" "LOCALHOST:$port" docs.localhost '[::1]:8080'; do
  [ "$(status_of / -H "Host: $host")" = 200 ] || fail "the preview refused the host name $host"
done
for host in example.test "example.test:$port" localhost.example.test 127.0.0.1.example.test "localhost:x" "192.0.2.1"; do
  [ "$(status_of / -H "Host: $host")" = 421 ] || fail "the preview answered to the host name $host"
  ! grep -q Edited "$test_root/body" || fail "a refused request got the page"
  [ "$(status_of /__ckdocs/events -H "Host: $host")" = 421 ] || fail "the event stream answered to the host name $host"
done
[ "$(status_of /nope.html)" = 404 ] || fail "a missing page is not a 404"
[ "$(status_of /../ckdocs.yml --path-as-is)" != 200 ] || fail "a file outside the site was served"
mkdir -p "$site/docs/public/.git" && printf 'secret' >"$site/docs/public/.git/config"
for path in /.ckdocs /.git/config /.GIT/config /%2egit/config; do
  [ "$(status_of "$path")" = 404 ] || fail "$path was served"
done
[ "$(status_of / -X POST -H 'Content-Length: 0')" = 405 ] || fail "POST was not refused"
stop
echo "docs_serve preview check passed"

# ---- a build that is stopped ------------------------------------------------

many="$test_root/many"
mkdir -p "$many/docs"
printf '# Home\n' >"$many/docs/README.md"
"$CKDOCS" build --quiet --root "$many" --out "$test_root/site" >"$test_root/build.log" 2>&1
python3 - "$many/docs" <<'PYTHON'
import os, sys
for number in range(1500):
    with open(os.path.join(sys.argv[1], "p%04d.md" % number), "w") as page:
        page.write("# Page %d\n\n" % number + "Some *words* to render, and `code`.\n\n" * 40)
PYTHON
"$CKDOCS" build --quiet --clean --root "$many" --out "$test_root/site" >"$test_root/build.log" 2>&1 &
serve_pid=$!
await "the build did not begin" sh -c "ls -d '$test_root'/site.tmp-*/site/index.html"
kill -INT "$serve_pid" 2>/dev/null || true
build_status=0
wait "$serve_pid" || build_status=$?
serve_pid=''
# A shell without job control starts background jobs with SIGINT ignored,
# and ckdocs leaves it so; TERM then has to do.
if [ "$build_status" -eq 0 ]; then
  "$CKDOCS" build --quiet --clean --root "$many" --out "$test_root/site2" >"$test_root/build.log" 2>&1 &
  serve_pid=$!
  await "the build did not begin" sh -c "ls -d '$test_root'/site2.tmp-*/site/index.html"
  kill -TERM "$serve_pid"
  wait "$serve_pid" || build_status=$?
  serve_pid=''
  [ "$build_status" -eq 143 ] && [ ! -e "$test_root/site2" ] || { cat "$test_root/build.log" >&2; fail "a stopped build answered $build_status"; }
else
  [ "$build_status" -eq 130 ] && [ ! -e "$test_root/site/p0001.html" ] || { cat "$test_root/build.log" >&2; fail "a stopped build answered $build_status"; }
fi
for left in "$test_root"/site*.tmp-*; do
  [ ! -e "$left" ] || fail "a stopped build left $left behind"
done
echo "docs_serve stop check passed"

# A build that was killed cannot clean up; the next one does.
"$CKDOCS" build --quiet --clean --root "$many" --out "$test_root/site3" >"$test_root/build.log" 2>&1 &
serve_pid=$!
await "the build did not begin" sh -c "ls -d '$test_root'/site3.tmp-*/site/index.html"
kill -KILL "$serve_pid"
wait "$serve_pid" 2>/dev/null || true
serve_pid=''
ls -d "$test_root"/site3.tmp-* >/dev/null 2>&1 || fail "the killed build left nothing to clear up"
rm -f "$many"/docs/p*.md
"$CKDOCS" build --quiet --clean --root "$many" --out "$test_root/site3" >"$test_root/build.log" 2>&1
! ls -d "$test_root"/site3.tmp-* >/dev/null 2>&1 || fail "what a killed build left was not cleared up"
echo "docs_serve integration test passed"
